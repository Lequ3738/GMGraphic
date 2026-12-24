#include "math_s.h"
#include "shader.h"
#include "draw_text.h"
#include "pixel_shader_defs.h"
#include "texture_atlas.h"    // texture_atlas_on_device_recreated(整设备重建恢复)
#include "vertex.h"           // vertex_on_device_recreated(同上)
#include "gpart.h"            // gpart_reset_pre/post(设备 Reset 回调)
#include "surface_depth.h"    // surface_depth_reset_pre(深度读回纹理)
#include "xxhash.hpp"          // 用户 shader 缓存 key 哈希
#include "../Librarys/buffer.h" // gm::buffer_* 函数指针(buffer 插件桥, vertex.cpp 同款)
#include <cstring>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <objbase.h>           // CoInitializeEx(worker 线程 COM 初始化)

// ============================================================================
// Variables
// ============================================================================

static d3d::Caps d3dcaps;                   // GPU capability struct

vert_ext vbuff_ext_int[vb_count];           // Internal vertex buffer (ext)
vert_default vbuff_default_int[vb_count];   // Internal vertex buffer (default)
uint vbuff_c;                               // Internal counter
D3DPRIMITIVETYPE vbuff_prim;                // Primitive to draw
bool vbuff_usevs;                           // Use vertex shader?
bool vbuff_autoinc;                         // Automatic increment?
bool vbuff_use_struct;                      // Use struct vertices instead of raw data?
bool vbuff_use_ext = false;                 // Use ext vertex buffer?

// ps-only shader(有 PS 无 VS)激活时自绘需绑透传 VS 喂 ps_3_0 的 v0/v1;
// 无 shader 时保持 FVP 固定管线。
static bool g_vs_needed = false;

namespace gm
{
    int argument_list = noone;
}

// ============================================================================
// Shader bundle 与 uniform 句柄
// ============================================================================

struct ShaderBundle
{
    dword vs = NULL;          // D3D8=DWORD 句柄; D3D9=对象指针(dword 往返)。NULL = 该阶段未用
    void* vs_table = nullptr; // ID3DXConstantTable*(HLSL 编译才有); asm 恒 NULL
    dword ps = NULL;
    void* ps_table = nullptr;
    std::unordered_map<std::string, int> uniform_cache;   // 名字 → 句柄备忘：同名重查返回同一句柄，不向 uniforms 表重复插入
};

struct UniformHandle
{
    int owner_shader = -1;          // 回指 shader, 用于销毁清理
    int ps_reg = -1;                // -1 = 该阶段未命中
    int vs_reg = -1;
    int ps_kind = d3d::CK_FLOAT;    // 寄存器类型(ConstKind): SM3.0 才有 int/bool, SM2.0 恒 FLOAT
    int vs_kind = d3d::CK_FLOAT;
    int ps_count = 1;               // RegisterCount: BOOL 用(bool 标量=1, bool4=4); FLOAT/INT 恒 1
    int vs_count = 1;
};

static std::unordered_map<int, ShaderBundle>  shaders;    // shader id → bundle
static std::unordered_map<int, UniformHandle> uniforms;   // uniform handle → 结构体
static int shader_id_counter = 1;                         // 从 1 递增(0 保留)
static int uniform_counter = 1;
static int current_shader = -1;                           // shader_current() 用

int sdf_shader = -1;                // SDF 字体着色器(id, init() 里按后端创建)
int sdf_shader_premul = -1;
int sdf_shader_uniform = -1;        // DX8: c0(scale/thickness) 的 uniform 句柄
int sdf_shader_uniform_buffer = -1; // DX9: "u_buffer"(thickness) 句柄
int sdf_shader_uniform_gamma = -1;  // DX9: "u_gamma"(边缘软度) 句柄

// ============================================================================
// Initialization
// ============================================================================

// 设备 Reset 前后总回调(定义见文件末尾; init 里注册到 GMDirectX9)。
void gmgraphic_reset_pre();
void gmgraphic_reset_post(bool recreated);

// Initializes device pointer, GPU information, buffers, etc.
exp_real init(gm_real arg_list)
{
    // 检测后端(D3D8 / D3D9)并缓存; 之后所有 d3d:: 调用按此分发。
    d3d::ensure_version((void*)gmapi->GetDirect3DDevice(), (void*)gmapi->GetDirect3DInterface());
    d3d::get_caps(d3dcaps);

    // 注册 FFP VS 槽到 GMDirectX9
    // GMDirectX9 未加载时静默跳过(纯 dx8 或未装插件)。
    {
        HMODULE hdx9 = GetModuleHandleA("GMDirectX9.dll");
        if (hdx9)
        {
            typedef int(__cdecl* GMDX9_REGISTER)(void**);
            GMDX9_REGISTER reg = (GMDX9_REGISTER)GetProcAddress(hdx9, "gmdx9_register_ffp_vs");
            if (reg)
                reg((void**)d3d::impl9::get_passthrough_vs_ptr());
        }
    }

    // 注册自动 flush 到 GMDirectX9: 引擎/其他 DLL 的任何绘制提交动作
    // (DrawPrimitive(UP)/Clear/渲染目标切换/EndScene)发生前自动刷图集批, 与原生
    // 绘制的穿插顺序由机制保证, 调用方无需再手写 force_draw_to_screen。未装
    // GMDirectX9 时静默跳过, 维持手动语义。
    {
        HMODULE hdx9 = GetModuleHandleA("GMDirectX9.dll");
        if (hdx9)
        {
            typedef int(__cdecl* GMDX9_FLUSHREG)(void(*)(void));
            GMDX9_FLUSHREG regf = (GMDX9_FLUSHREG)GetProcAddress(hdx9, "gmdx9_register_flush_callback");
            if (regf)
                regf(&atlas_flush_noexcept);
        }
    }

	// 注册设备 Reset 前后回调到 GMDirectX9: Reset 前释放 DEFAULT 池资源解除死锁,
	// Reset/重建后恢复插件资源。未装 GMDirectX9 时静默跳过(D3D8 后端本无此问题)。
	{
		HMODULE hdx9 = GetModuleHandleA("GMDirectX9.dll");
		if (hdx9)
		{
			typedef int(__cdecl* GMDX9_RESETREG)(void(*)(void), void(*)(bool));
			GMDX9_RESETREG regr = (GMDX9_RESETREG)GetProcAddress(hdx9, "gmdx9_register_reset_callback");
			if (regr)
				regr(&gmgraphic_reset_pre, &gmgraphic_reset_post);
		}
	}

	// 解析 GMDirectX9 状态影子表读口; 未装/旧版无此导出时批自愈自动落回全量快照。
	batch_state_init();

    gm::argument_list = (int)arg_list;

    // SDF 着色器按后端创建: DX8=asm ps_1.4, DX9=HLSL smoothstep(ps_sdf_hlsl)。
    // uniform 句柄: asm 用 "ps.0", HLSL 用 "u_buffer"/"u_gamma"。is_d3d9() 未定义, 直接用 d3d::version()。
    if (d3d::version() == d3d::V9)
    {
        sdf_shader = (int)shader_create(ps_sdf_hlsl, "", "mainPS");
        sdf_shader_premul = (int)shader_create(ps_sdf_hlsl_premul, "", "mainPS");
        sdf_shader_uniform_buffer = (int)shader_get_uniform(sdf_shader, "u_buffer");
        sdf_shader_uniform_gamma = (int)shader_get_uniform(sdf_shader, "u_gamma");
    }
    else
    {
        sdf_shader = (int)shader_create_asm("", ps_sdf);
        sdf_shader_premul = (int)shader_create_asm("", ps_sdf_premul);
        sdf_shader_uniform = (int)shader_get_uniform(sdf_shader, "ps.0");
    }
    sdf::shader = sdf_shader;

    return gtrue;
}

// ============================================================================
// Information
// ============================================================================

// GPU name.
exp_str d3d_dev_get_name() { return_string(d3dcaps.adapter_desc); }

// Maximum size of point primitives.
exp_real d3d_dev_get_point_max_size() { return (double)d3dcaps.max_point_size; }

// GPU pixel shader version. 10 to 14.
// Most modern GPUs support higher versions but they're not reported here.
exp_real d3d_dev_get_ps_version()
{
    uint v = (uint)d3dcaps.pixel_shader_version;
    return (double)((((v >> 8) & 0xFF) * 10) + (v & 0xFF));
}

// Maximum texture width. Applies to all graphical resources.
exp_real d3d_dev_get_tex_max_width() { return (double)d3dcaps.max_tex_w; }

// Height.
exp_real d3d_dev_get_tex_max_height() { return (double)d3dcaps.max_tex_h; }

// Maximum simultaneous textures. Limits how many texture stages you can use.
exp_real d3d_dev_get_tex_max_stages()
{
    return (double)d3dcaps.max_tex_stages;
}

// Free texture memory in bytes. Approximate. This ISN'T the VRAM size.
exp_real d3d_dev_get_tex_mem()
{
    return (double)d3d::get_available_tex_mem();
}

// ============================================================================
// Shader API
// ============================================================================

static bool is_d3d9() { return d3d::version() == d3d::V9; }

// 像素着色器 profile: 按设备能力选 SM3.0/SM2.0。ps-only 场景由后端保证有 VS 喂 ps_3_0 的
// v0(texcoord)/v1(color): GMDirectX9 钩子绑仿固定管线 VS, 本插件自绘绑共享透传 VS。
static const char* ps_profile()
{
    return (d3dcaps.pixel_shader_version >= D3DPS_VERSION(3, 0)) ? "ps_3_0" : "ps_2_0";
}
static const char* vs_profile()
{
    return (d3dcaps.vertex_shader_version >= D3DVS_VERSION(3, 0)) ? "vs_3_0" : "vs_2_0";
}

static void bundle_release(ShaderBundle& b)
{
    if (b.vs) d3d::delete_vertex_shader(b.vs);
    if (b.ps) d3d::delete_pixel_shader(b.ps);
    if (b.vs_table) d3d::release(b.vs_table);   // ID3DXConstantTable 是 COM 对象
    if (b.ps_table) d3d::release(b.ps_table);
    b = ShaderBundle{};
}

// 创建类导出共用兜底: 失败时释放已创建的对象 + 弹 gm 错误框。
#define shader_create_catch(funcname)                                                   \
    catch (const std::exception& e)                                                     \
    {                                                                                   \
        bundle_release(b);                                                              \
        gm::show_error("An error occurred while executing function " funcname           \
            " in GMGraphic.dll:\r\n" + std::string(e.what()), false);                   \
        return gerror;                                                                  \
    }

// 前缀语法 "ps." / "vs."
static int parse_prefix(const char* uni, const char** rest)
{
    if (_strnicmp(uni, "ps.", 3) == 0) { *rest = uni + 3; return 1; }
    if (_strnicmp(uni, "vs.", 3) == 0) { *rest = uni + 3; return 2; }
    *rest = uni;
    return 0;
}

// D3DX 编译诊断 → 短报错: 保留原始错误行, 其下附对应源行与列位指示(^),
// 不倾倒全量源码。诊断行形如 "(行[,列]): error|warning Xnnnn: 文本";
// 无定位的条目(如 X3501)与无法识别的行原样保留。
std::string format_shader_error(const std::string& err, const char* src)
{
    std::vector<std::string> lines;   // 预拆源码行供定位引用
    if (src && src[0])
    {
        const char* p = src;
        while (true)
        {
            const char* nl = strchr(p, '\n');
            std::string s = nl ? std::string(p, (size_t)(nl - p)) : std::string(p);
            if (!s.empty() && s.back() == '\r') s.pop_back();
            lines.push_back(std::move(s));
            if (!nl) break;
            p = nl + 1;
        }
    }

    std::string out;
    size_t pos = 0;
    while (pos < err.size())
    {
        size_t eol = err.find('\n', pos);
        std::string l = err.substr(pos, (eol == std::string::npos ? err.size() : eol) - pos);
        pos = (eol == std::string::npos) ? err.size() : eol + 1;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.empty()) continue;

        // 解析 "(行[,列]): "
        long line_no = 0, col = 0;
        size_t lp = l.find('('), rp = l.find("): ");
        if (lp != std::string::npos && rp != std::string::npos && rp > lp)
        {
            size_t i = lp + 1;
            bool ok = false;
            while (i < rp && isdigit((unsigned char)l[i]))
                { line_no = line_no * 10 + (l[i] - '0'); ++i; ok = true; }
            if (ok && i < rp && l[i] == ',')
            {
                ok = false;
                ++i;
                while (i < rp && isdigit((unsigned char)l[i]))
                    { col = col * 10 + (l[i] - '0'); ++i; ok = true; }
            }
            if (!(ok && i == rp)) { line_no = 0; col = 0; }
        }

        out += l + "\r\n";

        if (line_no > 0 && line_no <= (long)lines.size())
        {
            const std::string& sl = lines[(size_t)line_no - 1];

            // tab 展开为 4 空格; 列位折算到展开后的显示列(无列则指首非空白字符)。
            std::string disp;
            size_t caret = 0, char_idx = 0;
            bool caret_set = false;
            const size_t target = (col > 0) ? (size_t)(col - 1) : std::string::npos;
            for (unsigned char c : sl)
            {
                if (!caret_set && (target == std::string::npos
                        ? (c != ' ' && c != '\t') : char_idx >= target))
                    { caret = disp.size(); caret_set = true; }
                if (c == '\t') disp += "    ";
                else disp += (char)c;
                ++char_idx;
            }
            if (!caret_set) caret = disp.size();

            if (disp.size() > 160)
            {
                disp.resize(157);
                disp += "...";
                if (caret > 157) caret = 157;   // 错误列在截断区 → 指省略号起点
            }

            const std::string num = std::to_string(line_no);
            out += "  " + num + " | " + disp + "\r\n";
            out += "  " + std::string(num.size(), ' ') + " | "
                 + std::string(caret, ' ') + "^\r\n";
        }
        out += "\r\n";
    }

    if (out.empty()) return "(no diagnostic from compiler)";
    return out;
}

// ---- 创建 ----

// 编译 HLSL 单个阶段并创建设备对象。
// 返回 true = 阶段已创建; false = 该阶段 passthrough。
static bool compile_hlsl_stage(const char* src, const char* entry, const char* fallback,
                               const char* profile, bool is_vs, ShaderBundle& b)
{
    const char* use = (entry && entry[0]) ? entry : nullptr;
    bool default_entry = (use == nullptr);
    if (!use)
    {
        if (!strstr(src, fallback)) return false;
        use = fallback;
    }

    std::vector<BYTE> code;
    void* table = nullptr;
    std::string err;

    if (FAILED(d3d::compile_hlsl(src, strlen(src), use, profile, code, &table, &err)))
    {
        if (table) d3d::release(table);   // 防御: 失败时 D3DX 理论上置空
        
        // entry 为空时编译器报 X3501(无该入口)属正常 → passthrough 不弹错;
        // 其它真语法/语义错误才抛异常。
        if (default_entry && 
            (strstr(err.c_str(), "X3501") || strstr(err.c_str(), "entrypoint not found")))
        {
            return false;
        }

        throw std::runtime_error("Shader compile error (" + std::string(profile)
            + ", entry " + use + "):\r\n\r\n" + format_shader_error(err, src));
    }

    // 常量表先挂到 bundle: 若创建失败, 由外层 shader_create_catch 的 bundle_release 统一释放。
    if (is_vs)
    {
        b.vs_table = table;
        D3DCheck(d3d::create_vertex_shader(d3d::VERT_EXT, code.data(), nullptr, 0, &b.vs), 1);
    }
    else
    {
        b.ps_table = table;
        D3DCheck(d3d::create_pixel_shader(code.data(), &b.ps), 1);
    }
    return true;
}

// 创建 HLSL 着色器(单文件双入口, D3D9 only; D3D8 返回 -1)。GML 层变参 vs_entry/ps_entry。
exp_real shader_create(const char* src, const char* vs_entry, const char* ps_entry)
{
    ShaderBundle b;
    try
    {
        if (!is_d3d9()) return gerror;

        // 主线程同步编译: 若异步工作流仍在编译, 先等它落定(D3DXCompileShader
        // 无官方并发保证; 与 gpart_gpu_init 的同款防护)。
        shader_workflow_wait_finished();

        compile_hlsl_stage(src, vs_entry, "mainVS", vs_profile(), true, b);
        const char* psp = ps_profile();
        compile_hlsl_stage(src, ps_entry, "mainPS", psp, false, b);

        if (!b.vs && !b.ps) return gerror;

        int id = shader_id_counter++;
        shaders.emplace(id, b);
        return (double)id;
    }
    shader_create_catch("shader_create")
}

// 创建 asm 着色器(D3D8/9 通用)。vs/ps 空字符串 = 不用该阶段; 双空返回 -1。
exp_real shader_create_asm(const char* vs_src, const char* ps_src)
{
    ShaderBundle b;
    try
    {
        shader_workflow_wait_finished();   // 防 D3DX 汇编与 worker 并发(同 shader_create)

        if (vs_src && vs_src[0])
        {
            std::vector<BYTE> code, constants;
            std::string err;

            if (FAILED(d3d::assemble_vs(vs_src, strlen(vs_src), code, constants, &err)))
                throw std::runtime_error("Shader assembly error (VS):\r\n\r\n"
                    + format_shader_error(err, vs_src));

            D3DCheck(d3d::create_vertex_shader(d3d::VERT_EXT, code.data(), constants.data(), 
                constants.size(), &b.vs), 2);
        }

        if (ps_src && ps_src[0])
        {
            if (d3dcaps.pixel_shader_version < D3DPS_VERSION(1, 4))
                throw std::runtime_error("PS 1.4 unsupported by GPU.");

            std::vector<BYTE> code;
            std::string err;
            if (FAILED(d3d::assemble_ps(ps_src, strlen(ps_src), code, &err)))
                throw std::runtime_error("Shader assembly error (PS):\r\n\r\n"
                    + format_shader_error(err, ps_src));

            D3DCheck(d3d::create_pixel_shader(code.data(), &b.ps), 3);
        }

        if (!b.vs && !b.ps) return gerror;   // 双空 → -1

        int id = shader_id_counter++;
        shaders.emplace(id, b);
        return (double)id;
    }
    shader_create_catch("shader_create_asm")
}

// ---- #include VFS ----

// 推入/覆盖一个编译期包含(启动与热重载前全量重推; 键 = #include 引号内原文,
// 大小写不敏感匹配)。仅 D3D9 实际生效(D3D8 接受但编译器无 include 能力)。
exp_real shader_include_set(const char* name, const char* content)
{
    if (!name || !name[0] || !content) return gerror;
    return d3d::include_set(name, content) ? gtrue : gerror;
}

exp_real shader_include_delete(const char* name)
{
    if (!name || !name[0]) return gerror;
    return d3d::include_delete(name) ? gtrue : gerror;
}

exp_real shader_include_clear()
{
    d3d::include_clear();
    return gtrue;
}

// ---- 销毁 / 设置 ----

// 释放 vs/ps 对象 + 常量表; 清理该 shader 的 uniform map 条目。
exp_real shader_destroy(double sh)
{
    try
    {
        int id = (int)sh;
        auto it = shaders.find(id);
        if (it == shaders.end()) return gerror;

        for (auto uit = uniforms.begin(); uit != uniforms.end(); )
        {
            if (uit->second.owner_shader == id) uit = uniforms.erase(uit);
            else ++uit;
        }

        bundle_release(it->second);   // COM Release 无 HRESULT, 不需 D3DCheck
        shaders.erase(it);

        if (current_shader == id) current_shader = -1;
        return gtrue;
    }
    simple_catch("shader_destroy", gerror)
}

// 绑定 vs+ps; 自动 SetDefaults(仅非空常量表 = HLSL; asm 靠字节码里的 def, 跳过)。
exp_real shader_set(double sh)
{
    try
    {
        int id = (int)sh;
        if (id < 0) return shader_reset();

        auto it = shaders.find(id);
        if (it == shaders.end()) return gerror;

        ShaderBundle& b = it->second;

        if (b.vs)
        {
            vbuff_usevs = true;
            g_vs_needed = false;
            D3DCheck(d3d::set_vertex_shader(false, 0, b.vs), 1);
        }
        else
        {
            vbuff_usevs = false;
            g_vs_needed = true;
            if (is_d3d9())
                D3DCheck(d3d::set_vertex_shader_passthrough(d3d::VERT_DEFAULT), 2);
            else
                D3DCheck(d3d::set_vertex_shader(true, fvf_ext, 0), 2);
        }
        
        D3DCheck(d3d::set_pixel_shader(b.ps), 3);
        
        if (b.vs_table) D3DCheck(d3d::constant_table_set_defaults(b.vs_table), 4);
        if (b.ps_table) D3DCheck(d3d::constant_table_set_defaults(b.ps_table), 5);

        current_shader = id;
        return gtrue;
    }
    simple_catch("shader_set", gerror)
}

// 解除 shader(回到 FVF), 等价 shader_set(-1)。
exp_real shader_reset()
{
    try
    {
        vbuff_usevs = false;
        g_vs_needed = false;   // 解除 shader 后回到 FVP 固定管线, 不再需要透传 VS
        D3DCheck(d3d::set_vertex_shader(true, fvf_ext, 0), 1);
        D3DCheck(d3d::set_pixel_shader(0), 2);
        current_shader = -1;
        return gtrue;
    }
    simple_catch("shader_reset", gerror)
}

// 当前绑定 shader, 无则 -1。
exp_real shader_current() { return (double)current_shader; }

// vertex_* submit: whether current shader has a VS (used to pick VS for custom decl).
bool vertex_current_vs(dword* vs_out)
{
    if (current_shader < 0) return false;
    auto it = shaders.find(current_shader);
    if (it == shaders.end() || !it->second.vs) return false;
    *vs_out = it->second.vs;
    return true;
}

// ---- uniform 查找 ----

exp_real shader_get_uniform(double sh, const char* uni)
{
    int id = (int)sh;
    auto it = shaders.find(id);
    if (it == shaders.end()) return gerror;

    ShaderBundle& b = it->second;
    const char* name = nullptr;
    int prefix = parse_prefix(uni, &name);

    // 备忘命中直接返回；键取原始实参，ps./vs. 前缀变体各自成键，语义与逐次查询一致
    auto hit = b.uniform_cache.find(uni);
    if (hit != b.uniform_cache.end()) return (double)hit->second;

    UniformHandle uh;
    uh.owner_shader = id;

    bool has_hlsl = (b.ps_table || b.vs_table);
    if (has_hlsl)
    {
        if (prefix == 0 || prefix == 1)
        {
            uh.ps_reg = -1; uh.ps_kind = d3d::CK_FLOAT; uh.ps_count = 1;
            if (b.ps_table)
            {
                void* h = d3d::constant_table_get_constant_by_name(b.ps_table, name);
                if (h)
                {
                    d3d::UniformLoc loc = d3d::constant_table_get_uniform(b.ps_table, h);
                    uh.ps_reg = loc.reg; uh.ps_kind = loc.kind; uh.ps_count = loc.count;
                }
            }
        }
        if (prefix == 0 || prefix == 2)
        {
            uh.vs_reg = -1; uh.vs_kind = d3d::CK_FLOAT; uh.vs_count = 1;
            if (b.vs_table)
            {
                void* h = d3d::constant_table_get_constant_by_name(b.vs_table, name);
                if (h)
                {
                    d3d::UniformLoc loc = d3d::constant_table_get_uniform(b.vs_table, h);
                    uh.vs_reg = loc.reg; uh.vs_kind = loc.kind; uh.vs_count = loc.count;
                }
            }
        }
    }
    else
    {
        // asm 句柄只认纯数字寄存器串; 非数字(HLSL 习惯名/手误)报 -1, 不得静默落成 0 号寄存器
        char* end = nullptr;
        long reg = strtol(name, &end, 10);
        if (end == name || *end != '\0') return gerror;
        if (prefix == 0)      { uh.ps_reg = (int)reg; uh.vs_reg = (int)reg; }
        else if (prefix == 1) { uh.ps_reg = (int)reg; uh.vs_reg = -1; }
        else                  { uh.ps_reg = -1; uh.vs_reg = (int)reg; }
    }

    if (uh.ps_reg < 0 && uh.vs_reg < 0) return gerror;

    int hid = uniform_counter++;
    uniforms.emplace(hid, uh);
    b.uniform_cache.emplace(uni, hid);
    return (double)hid;
}

// uniform 是否存在(HLSL 专用, 依赖常量表; D3D8 返回 gfalse)。
exp_real shader_has_uniform(double sh, const char* uni)
{
    if (!is_d3d9()) return gfalse;

    int id = (int)sh;
    auto it = shaders.find(id);
    if (it == shaders.end()) return gfalse;

    ShaderBundle& b = it->second;
    if (!b.ps_table && !b.vs_table) return gfalse;   // asm 无常量表

    const char* name = nullptr;
    int prefix = parse_prefix(uni, &name);

    bool found = false;
    if (prefix == 0 || prefix == 1)
        if (b.ps_table && d3d::constant_table_get_constant_by_name(b.ps_table, name)) found = true;
    if (prefix == 0 || prefix == 2)
        if (b.vs_table && d3d::constant_table_get_constant_by_name(b.vs_table, name)) found = true;
    return found ? gtrue : gfalse;
}

// 采样器句柄(配 texture_set_stage)。asm 数字串转整数; HLSL 查常量表(只认采样器常量)。
exp_real shader_get_sampler_index(double sh, const char* uni)
{
    int id = (int)sh;
    auto it = shaders.find(id);
    if (it == shaders.end()) return gerror;

    ShaderBundle& b = it->second;
    const char* name = nullptr;
    int prefix = parse_prefix(uni, &name);

    if (!b.ps_table && !b.vs_table)
    {
        // asm: 只认纯数字采样器号, 非数字报 -1; 与 shader_get_uniform 的 asm 侧同一口径
        char* end = nullptr;
        long reg = strtol(name, &end, 10);
        if (end == name || *end != '\0') return gerror;
        return (double)reg;
    }

    // HLSL: 查 ps 表优先, 其次 vs 表; 只认采样器(按寄存器组判定, 采样器不占常量寄存器空间)。
    void* h = nullptr;
    if ((prefix == 0 || prefix == 1) && b.ps_table)
        h = d3d::constant_table_get_constant_by_name(b.ps_table, name);
    int stage = -1;
    if (h) stage = d3d::constant_table_get_sampler_register(b.ps_table, h);
    if (stage < 0 && (prefix == 0 || prefix == 2) && b.vs_table)
    {
        h = d3d::constant_table_get_constant_by_name(b.vs_table, name);
        if (h) stage = d3d::constant_table_get_sampler_register(b.vs_table, h);
    }
    if (stage < 0) return gerror;
    return (double)stage;
}

// ---- uniform 写入(固定参导出, GML 层变参脚本分发到 _4f/_4i/_4b) ----

// 查句柄 → 按结构体写对应阶段(-1 的阶段跳过)。
// 非法句柄 / D3D 调用失败 → 抛异常, 由各导出 try/simple_catch 统一兜底(弹错误框)。
static void uniform_set_impl(double h, const float v[4])
{
    auto it = uniforms.find((int)h);
    if (it == uniforms.end())
        throw std::runtime_error("Invalid uniform handle.");

    const UniformHandle& uh = it->second;
    // 按寄存器类型分发(SM3.0 int→SetI/bool→SetB, SM2.0 恒 float→SetF)。
    // BOOL 寄存器是标量库, 每寄存器吃 v 的 1 个分量, 数量钳到 4 —— 导出只有 4 个 float,
    // 更长的 bool 数组经本 API 只能写前 4 个; FLOAT/INT 恒 1 个寄存器, 矩阵走
    // shader_set_uniform_matrix(自带 16 float 缓冲)。
    const DWORD ps_n = (uh.ps_kind == d3d::CK_BOOL) ? (DWORD)(uh.ps_count < 4 ? uh.ps_count : 4) : 1;
    const DWORD vs_n = (uh.vs_kind == d3d::CK_BOOL) ? (DWORD)(uh.vs_count < 4 ? uh.vs_count : 4) : 1;
    if (uh.ps_reg >= 0)
        D3DCheck(d3d::set_ps_const_typed((DWORD)uh.ps_reg, (d3d::ConstKind)uh.ps_kind, v, ps_n), 1);
    if (uh.vs_reg >= 0)
        D3DCheck(d3d::set_vs_const_typed((DWORD)uh.vs_reg, (d3d::ConstKind)uh.vs_kind, v, vs_n), 2);
}

exp_real shader_set_uniform_f(double h, double x, double y, double z, double w)
{
    try
    {
        float v[4] = { (float)x, (float)y, (float)z, (float)w };
        uniform_set_impl(h, v);
        return gtrue;
    }
    simple_catch("shader_set_uniform_f", gerror)
}

exp_real shader_set_uniform_i(double h, double x, double y, double z, double w)
{
    // 值以 float 传入; 底层按 uniform 声明的寄存器类型分发 —— SM3.0 int uniform → SetI,
    // SM2.0 无 int 寄存器(编译器编进 float)→ SetF。GML 侧 _i/_f 都可用同一句柄。
    try
    {
        float v[4] = { (float)x, (float)y, (float)z, (float)w };
        uniform_set_impl(h, v);
        return gtrue;
    }
    simple_catch("shader_set_uniform_i", gerror)
}

exp_real shader_set_uniform_b(double h, double x, double y, double z, double w)
{
    try
    {
        float v[4] = {
            (x >= 0.5) ? 1.f : 0.f,
            (y >= 0.5) ? 1.f : 0.f,
            (z >= 0.5) ? 1.f : 0.f,
            (w >= 0.5) ? 1.f : 0.f
        };
        uniform_set_impl(h, v);
        return gtrue;
    }
    simple_catch("shader_set_uniform_b", gerror)
}

exp_real shader_set_uniform_color(double h, double col, double alpha)
{
    try
    {
        int c = (int)col;
        float v[4] = { (float)col_red(c) / 255.0f, (float)col_green(c) / 255.0f,
                       (float)col_blue(c) / 255.0f, (float)clamp(alpha, 0.0, 1.0) };
        uniform_set_impl(h, v);
        return gtrue;
    }
    simple_catch("shader_set_uniform_color", gerror)
}

// ---- 数组 uniform 写入: 三入口 = 输入值域契约 + 可证明错配校验 ----

// 数组入口契约。入口名声明调用方喂的值域, 导出名与转换一一对应, 不做暗中变换;
// 写入路由仍按句柄自带 kind 分寄存器库 —— D3D9 设备级要求库匹配声明, 且 SM2
// 回落时 int/bool 侵蚀进 float 库、常量表类型信息丢失, 路由不随入口变。
enum ArrayContract { AC_FLOAT, AC_INT, AC_BOOL };

// 三数组入口共享行读取循环。varName = 当前实例上与 uniform 同名的二维数组变量名:
// GMS2 同名函数的 GM8 现实等价物, 签名偏差 = 数组引用在此为变量名串(GM8 数组
// 过不了 external_call)。实际数组形状即协议: 有效寄存器 = min(声明寄存器数,
// 实际行数), 短行/缺行/非实数元素一律补 0。返回 false = 喂零语义(未知名/缺变量);
// 抛异常 = 句柄非法或类型错配(经各导出 simple_catch 弹错误框)。
// 契约变换(三入口唯一分叉点):
// - AC_FLOAT: 原样 float。
// - AC_INT: 截断为 int(向零取整, 与库级 SetI 同口径)。
// - AC_BOOL: 按 >=0.5 归一。
// 校验(可证明才报错):
// - float/int 契约对 BOOL 声明报错 —— bool 归一是唯一静默损坏数据的错配
//   (如 0.3 阈值灌进 bool uniform 变 0), 常量表有类型信息就必须拦。
// - b 契约对任何声明宽容: 归一后的 0/1 对三个寄存器库皆合法。
// - FLOAT 声明恒宽容: 是 INT/BOOL 的 SM2 侵蚀路径, 截断/归一由契约保证,
//   走 float 库后可见结果与 SM3 专用库一致。
static bool uniform_set_array_impl(double h, const char* varName, ArrayContract ask)
{
    auto it = uniforms.find((int)h);
    if (it == uniforms.end())
        throw std::runtime_error("Invalid uniform handle.");
    const UniformHandle& uh = it->second;

    if (ask != AC_BOOL &&
        ((uh.ps_reg >= 0 && uh.ps_kind == d3d::CK_BOOL) ||
         (uh.vs_reg >= 0 && uh.vs_kind == d3d::CK_BOOL)))
        throw std::runtime_error(
            "Uniform is declared bool: float/int array data would be silently "
            "normalized. Use shader_set_uniform_b_array.");

    // 声明寄存器数上限: 两阶段都命中时取大者(同一数组在两阶段声明一致)。
    // count 折算口径(shaArrProbe float4 probeArr[8] 实锤): D3DX 常量表
    // GetConstantDesc 的 RegisterCount 对 float4 数组 = 寄存器数, 与元素数同值
    // (每元素独占一个 float4 寄存器; 两者只在标量数组上分叉, 如 float[16] 元素
    // 16 折 4 寄存器, 本 API 按 float4 数组设计, 标量数组不在此契约内)。
    // 取值出处: d3d_adapter9.cpp constant_table_get_uniform 的 loc.count =
    // desc.RegisterCount(与 shader_get_uniform 写进 UniformHandle 的同一字段)。
    int decl = -1;
    if (uh.vs_reg >= 0) decl = uh.vs_count;
    if (uh.ps_reg >= 0 && uh.ps_count > decl) decl = uh.ps_count;

    // 按名直读当前实例变量(纯结构直读, 零 runner 调用; 读路径不需要 inner 钩子)。
    int varid = gmapi->GetSymbolID(varName);
    if (varid < 0) return false;                           // 未知名: 喂零语义
    gm::PGMVARIABLE gmvar = gmapi->GetLocalVariablePtr(gm::self, varid);
    if (gmvar == nullptr || !gmvar->values) return false;  // 缺变量/标量: 行数 0

    int rows = (int)gmvar->GetFirstDimensionSize();
    if (decl >= 0 && rows > decl) rows = decl;              // 声明数只是上限

    // GM8 数组存储布局(objVsProbe probeArr + shaArrProbe 实锤): flat 下标 0
    // (即 arr[0,0])存在变量自身的 GMVALUE 槽位(gmvar->real), 不在 values[0][0]
    // —— 那里是恒 0 占位; 其余元素 values[r][j] = arr[r,j] 自然映射(GML 读写两路
    // 皆然)。只写了 flat 0 的变量 values 为空, 落在上面的标量分支(喂零语义)。
    bool has_flat0 = (gmvar->type == gm::VT_REAL);

    for (int r = 0; r < rows; ++r)
    {
        float m[4] = { 0, 0, 0, 0 };
        if (gmvar->values[r])                               // 空行: 该寄存器补零
        {
            int cols = (int)gmvar->GetSecondDimensionSize(r);
            if (cols > 4) cols = 4;
            for (int j = 0; j < cols; ++j)
            {
                if (r == 0 && j == 0)
                {
                    if (has_flat0) m[0] = (float)gmvar->real;
                    continue;
                }
                if (gmvar->values[r][j].type == gm::VT_REAL) // 非实数元素补零
                    m[j] = (float)gmvar->values[r][j].real;
            }
        }
        else if (r == 0 && has_flat0)
        {
            m[0] = (float)gmvar->real;              // 行结构缺行但 flat 0 在变量槽
        }
        if (ask == AC_INT)
            for (int j = 0; j < 4; ++j) m[j] = (float)(int)m[j];
        else if (ask == AC_BOOL)
            for (int j = 0; j < 4; ++j) m[j] = (m[j] >= 0.5f) ? 1.f : 0.f;
        // int/bool 常量库仅 VS 存在, ps_reg = -1 天然跳过; 库级 CK_BOOL 分支
        // 另有一道 >=0.5 兜底, 与入口归一同口径。
        if (uh.ps_reg >= 0)
            D3DCheck(d3d::set_ps_const_typed((DWORD)(uh.ps_reg + r),
                (d3d::ConstKind)uh.ps_kind, m, 1), 1);
        if (uh.vs_reg >= 0)
            D3DCheck(d3d::set_vs_const_typed((DWORD)(uh.vs_reg + r),
                (d3d::ConstKind)uh.vs_kind, m, 1), 1);
    }
    return true;
}

// 数组写入三入口。GMS2 对齐: f_array/i_array 同名同位; b_array 为本插件扩展
// (GMS2 无 _b 族, 与标量 _b 同理: D3D9 有真 BOOL 寄存器库)。
exp_real shader_set_uniform_f_array(double h, const char* varName)
{
    try
    {
        return uniform_set_array_impl(h, varName, AC_FLOAT) ? gtrue : gfalse;
    }
    simple_catch("shader_set_uniform_f_array", gerror)
}

exp_real shader_set_uniform_i_array(double h, const char* varName)
{
    try
    {
        return uniform_set_array_impl(h, varName, AC_INT) ? gtrue : gfalse;
    }
    simple_catch("shader_set_uniform_i_array", gerror)
}

exp_real shader_set_uniform_b_array(double h, const char* varName)
{
    try
    {
        return uniform_set_array_impl(h, varName, AC_BOOL) ? gtrue : gfalse;
    }
    simple_catch("shader_set_uniform_b_array", gerror)
}

// ---- buffer uniform 写入: f_buffer = GMS2 同名同参补齐(手册: 从 buffer 的 offset 字节
//      起连续 count 个 buffer_f32 设给句柄对应 uniform); i/b_buffer = 本插件扩展,
//      与 _array 族同口径(GMS2 无 _b 族, i_buffer 同样缺位) ----

// 三 buffer 入口共享实现。buffer 内容契约 = 从 offset 字节起连续 count 个指定类型的值,
// 本套 buffer 原生排布(紧凑小端、对齐恒 1): f = buffer_f32, i = buffer_int32,
// b = 单字节(GMS2 buffer_bool 同为 1 字节)。句柄侧校验与 _array 族一致:
// float/int 契约对 BOOL 声明报错, b 契约宽容。行数 = ceil(count/4), 钳到声明寄存器数。
// buffer 内存经 buffer 模块按 id 现取(vertex_*_from_buffer 同款通道, 指针不出 GML↔DLL
// 边界), 地址/长度每次现取不缓存(buffer 可被改写/增长/销毁); 模块未导入即报错
// (graphic_dll_init 已在 Http.dll 装载后统一调 ImportBufferModule)。
static void buffer_plugin_guard()
{
    if (BufferDLL == nullptr || gm::buffer_exists == nullptr || gm::buffer_get_size == nullptr
        || gm::buffer_get_address == nullptr)
        throw std::runtime_error("Buffer plugin not imported (call ImportBufferModule first).");
}

static bool uniform_set_buffer_impl(double h, double buffer, double offset, double count, ArrayContract ask)
{
    auto it = uniforms.find((int)h);
    if (it == uniforms.end())
        throw std::runtime_error("Invalid uniform handle.");
    const UniformHandle& uh = it->second;

    if (ask != AC_BOOL &&
        ((uh.ps_reg >= 0 && uh.ps_kind == d3d::CK_BOOL) ||
         (uh.vs_reg >= 0 && uh.vs_kind == d3d::CK_BOOL)))
        throw std::runtime_error(
            "Uniform is declared bool: float/int buffer data would be silently "
            "normalized. Use shader_set_uniform_b_buffer.");

    buffer_plugin_guard();
    if (gm::buffer_exists(buffer) < 1.0) throw std::runtime_error("Invalid buffer.");

    char* addr = (char*)(intptr_t)gm::buffer_get_address(buffer, 0.0);
    if (!addr) throw std::runtime_error("Buffer returned a null address.");
    size_t len = (size_t)gm::buffer_get_size(buffer);

    if (offset < 0 || count < 0)
        throw std::runtime_error("Negative offset/count.");
    size_t off = (size_t)offset;
    size_t n = (size_t)count;
    if (off + n * 4 > len)
        throw std::runtime_error("Buffer range out of bounds (offset/count exceed buffer size).");

    // 行数 = ceil(count/4), 钳到声明寄存器数(与 _array 族同一上限口径)
    int decl = -1;
    if (uh.vs_reg >= 0) decl = uh.vs_count;
    if (uh.ps_reg >= 0 && uh.ps_count > decl) decl = uh.ps_count;
    size_t rows = (n + 3) / 4;
    if (decl >= 0 && rows > (size_t)decl) rows = (size_t)decl;

    const unsigned char* src = (const unsigned char*)addr + off;
    for (size_t r = 0; r < rows; ++r)
    {
        float m[4] = { 0, 0, 0, 0 };
        size_t base = r * 4;
        size_t cols = (n - base < 4) ? (n - base) : 4;
        if (ask == AC_FLOAT)
        {
            for (size_t j = 0; j < cols; ++j)
                memcpy(&m[j], src + (base + j) * 4, 4);
        }
        else if (ask == AC_INT)
        {
            for (size_t j = 0; j < cols; ++j)
            {
                int iv;
                memcpy(&iv, src + (base + j) * 4, 4);
                m[j] = (float)iv;
            }
        }
        else
        {
            for (size_t j = 0; j < cols; ++j)
                m[j] = (src[base + j] != 0) ? 1.f : 0.f;
        }
        if (uh.ps_reg >= 0)
            D3DCheck(d3d::set_ps_const_typed((DWORD)(uh.ps_reg + r),
                (d3d::ConstKind)uh.ps_kind, m, 1), 1);
        if (uh.vs_reg >= 0)
            D3DCheck(d3d::set_vs_const_typed((DWORD)(uh.vs_reg + r),
                (d3d::ConstKind)uh.vs_kind, m, 1), 1);
    }
    return true;
}

exp_real shader_set_uniform_f_buffer(double h, double buffer, double offset, double count)
{
    try
    {
        return uniform_set_buffer_impl(h, buffer, offset, count, AC_FLOAT) ? gtrue : gfalse;
    }
    simple_catch("shader_set_uniform_f_buffer", gerror)
}

exp_real shader_set_uniform_i_buffer(double h, double buffer, double offset, double count)
{
    try
    {
        return uniform_set_buffer_impl(h, buffer, offset, count, AC_INT) ? gtrue : gfalse;
    }
    simple_catch("shader_set_uniform_i_buffer", gerror)
}

exp_real shader_set_uniform_b_buffer(double h, double buffer, double offset, double count)
{
    try
    {
        return uniform_set_buffer_impl(h, buffer, offset, count, AC_BOOL) ? gtrue : gfalse;
    }
    simple_catch("shader_set_uniform_b_buffer", gerror)
}

static void mat_mul(float* c, const float* a, const float* b)
{
    for (int r = 0; r < 4; r++)
    {
        for (int col = 0; col < 4; col++)
        {
            float s = 0.0f;
            for (int k = 0; k < 4; k++)
                s += a[r * 4 + k] * b[k * 4 + col];
            c[r * 4 + col] = s;
        }
    }
}

// 设矩阵 uniform。mtx_type 掩码: world=1 / view=2 / projection=4 / wvp=7。
// size = 写几个寄存器(默认 4)。行主序直写不转置(HLSL 用 mul(pos, mtx))。
exp_real shader_set_uniform_matrix(double h, double mtx_type, double size)
{
    try
    {
        auto it = uniforms.find((int)h);
        if (it == uniforms.end())
            throw std::runtime_error("Invalid uniform handle.");
        const UniformHandle& uh = it->second;

        int mask = (int)mtx_type;
        int regs = (int)size; if (regs < 1) regs = 4;

        float m[16];
        if (mask & 1)
            D3DCheck(d3d::get_transform(D3DTS_WORLD, m), 1);
        else
            for (int i = 0; i < 16; i++) m[i] = (i % 5 == 0) ? 1.0f : 0.0f;   // 单位矩阵

        // 基准 = world(或 identity); 依次右乘 view / projection。mat_mul 不能原地(会读到已写值)。
        if (mask & 2)
        {
            float t[16], r[16];
            D3DCheck(d3d::get_transform(D3DTS_VIEW, t), 2);
            mat_mul(r, m, t);
            memcpy(m, r, sizeof r);
        }
        if (mask & 4)
        {
            float t[16], r[16];
            D3DCheck(d3d::get_transform(D3DTS_PROJECTION, t), 3);
            mat_mul(r, m, t);
            memcpy(m, r, sizeof r);
        }

        // 矩阵恒为 float4x4, 强制 float 寄存器(与声明的 float 类型一致)。
        if (uh.ps_reg >= 0)
            D3DCheck(d3d::set_ps_const_typed((DWORD)uh.ps_reg, d3d::CK_FLOAT, m, (DWORD)regs), 4);
        if (uh.vs_reg >= 0)
            D3DCheck(d3d::set_vs_const_typed((DWORD)uh.vs_reg, d3d::CK_FLOAT, m, (DWORD)regs), 5);
        return gtrue;
    }
    simple_catch("shader_set_uniform_matrix", gerror)
}

// ============================================================================
// Sampler stages(GMS2 gpu_set_tex*_ext 家族)
// ============================================================================

// 每 stage 的绑定影子表：记录纹理来源与逻辑 UV 到图集 UV 的仿射变换。
// kind: 0=native, 1=atlas_view；uv: [m00,m01,m10,m11,tx,ty]。
struct stage_binding
{
    void* texture = nullptr;
    int kind = 0;
    int source_texid = -1;
    float uv[6] = { 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
    bool valid = false;
};

static constexpr int STAGE_BINDING_COUNT = 8;
static constexpr float k_identity_uv[6] = { 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
static stage_binding g_stage_bindings[STAGE_BINDING_COUNT];

static void stage_binding_reset(uint s)
{
    if (s < (uint)STAGE_BINDING_COUNT)
        g_stage_bindings[s] = stage_binding{};
}

static void stage_binding_clear_all()
{
    for (int i = 0; i < STAGE_BINDING_COUNT; i++)
        g_stage_bindings[i] = stage_binding{};
}

static void stage_binding_set(uint s, void* texture, int kind, int source_texid,
    const float uv[6])
{
    if (s >= (uint)STAGE_BINDING_COUNT)
        return;
    stage_binding& b = g_stage_bindings[s];
    b.texture = texture;
    b.kind = kind;
    b.source_texid = source_texid;
    memcpy(b.uv, uv, sizeof(b.uv));
    b.valid = true;
}

static double set_stage_impl(double samp, double tex, bool apply_uv)
{
    uint s = (uint)samp;

    if (s >= d3dcaps.max_tex_stages)
        return gerror;

    if (tex < 0.0)
    {
        stage_binding_reset(s);
        d3dcheck(d3d::set_texture(s, nullptr));
    }

    if (tex < (double)TEXTURE_START_POSITION)
    {
        void* t = (void*)gmapi->GetDirect3DTexture((int)tex);   // 不透明: 不直接调它的方法

        if (t == nullptr)
            return gerror;

        HRESULT hr = d3d::set_texture(s, t);
        if (SUCCEEDED(hr))
            stage_binding_set(s, t, 0, (int)tex, k_identity_uv);
        return (hr == D3D_OK) ? gtrue : gfalse;
    }

    uint id = (uint)tex;
    auto it = game_textures.find(id);
    if (it == game_textures.end() || it->second == nullptr)
    {
        stage_binding_reset(s);
        d3d::set_texture(s, nullptr);
        return gerror;
    }

    texture_atlas::images::sub_image* sub = it->second;
    texture_atlas* atlas = nullptr;
    auto img_it = game_images.find(sub->image_id);
    if (img_it != game_images.end() && img_it->second != nullptr)
    {
        auto atlas_it = game_texture_atlas.find(img_it->second->atlas_id);
        if (atlas_it != game_texture_atlas.end() && atlas_it->second != nullptr)
            atlas = atlas_it->second.get();
    }

    if (atlas == nullptr || atlas->texture == nullptr)
    {
        stage_binding_reset(s);
        d3d::set_texture(s, nullptr);
        return gerror;
    }

    float uv[6];
    if (apply_uv)
        atlas_sub_image_uv_transform(*sub, atlas->size, uv);
    else
        memcpy(uv, k_identity_uv, sizeof(uv));

    HRESULT hr = d3d::set_texture(s, atlas->texture);
    if (SUCCEEDED(hr))
        stage_binding_set(s, atlas->texture, 1, (int)id, uv);
    return (hr == D3D_OK) ? gtrue : gfalse;
}

// 绑定纹理到采样器(GMS2 texture_set_stage 同名)。tex < 0 清空该 stage。
// 虚拟 ID 绑所属图集纹理并记录子图 UV 变换；空白/无效返回 gerror 并清空绑定。
exp_real texture_set_stage(double samp, double tex)
{
    return set_stage_impl(samp, tex, true);
}

exp_real texture_set_stage_raw(double samp, double tex)
{
    return set_stage_impl(samp, tex, false);
}

bool texture_stage_get_uv_transform(int stage, float out[6])
{
    if (out == nullptr)
        return false;
    if (stage < 0 || stage >= STAGE_BINDING_COUNT || !g_stage_bindings[stage].valid)
    {
        memcpy(out, k_identity_uv, sizeof(float) * 6);
        return false;
    }
    memcpy(out, g_stage_bindings[stage].uv, sizeof(float) * 6);
    return true;
}

bool texture_stage_is_identity(int stage)
{
    if (stage < 0 || stage >= STAGE_BINDING_COUNT)
        return true;
    const stage_binding& b = g_stage_bindings[stage];
    if (!b.valid)
        return true;
    for (int i = 0; i < 6; i++)
    {
        float d = b.uv[i] - k_identity_uv[i];
        if (d > 1e-6f || d < -1e-6f)
            return false;
    }
    return true;
}

// 内部助手(不导出): 清空所有纹理 stage(替代旧 d3d_set_tex_all)。
void texture_clear_all()
{
    for (uint i = 0; i < d3dcaps.max_tex_stages; i++)
        d3d::set_texture(i, nullptr);
    stage_binding_clear_all();
}

// 共享 1x1 白纹理: 自定义 shader 下无纹理图元的采样兜底 —— 可编程 PS 对空采样器
// 的 tex2D 返回黑, 绑白后退化为纯顶点色(FFP 观感)。
// 格式/池用字面量: A8R8G8B8=21、POOL_MANAGED=1(DX8/DX9 枚举同值, 见 d3d_adapter.h 头注);
// MANAGED 池跨设备 Reset 存活。进程生命周期内常驻(与 sdf_shader 等内部资源同策略)。
static void* s_white_tex = nullptr;

void texture_bind_white_stage0()
{
    stage_binding_clear_all();
    for (uint i = 1; i < d3dcaps.max_tex_stages; i++)
        d3d::set_texture(i, nullptr);

    if (!s_white_tex)
    {
        void* t = nullptr;
        if (SUCCEEDED(d3d::create_texture(1, 1, 1, 0, 21 /*A8R8G8B8*/, 1 /*MANAGED*/, &t)))
        {
            const dword px = 0xFFFFFFFFu;
            if (SUCCEEDED(d3d::upload_texture(t, 1, 1, 21, &px, sizeof(dword))))
                s_white_tex = t;
            else
                d3d::release(t);   // 上传失败不缓存, 下次重试
        }
    }

    d3d::set_texture(0, s_white_tex);   // 创建失败时为 null → DX9+GMDirectX9 下由
                                        // SetTexture_wrap 白像素兜底再接一层
    if (s_white_tex != nullptr)
        stage_binding_set(0, s_white_tex, 0, -1, k_identity_uv);
}

// 采样器基础过滤(GMS2 gpu_set_texfilter_ext, 参数扩展为 D3D 过滤值)。
// filter: 0=point(最近邻)/1=linear(双线性)/2=anisotropic/3=none。

// ---- 采样器状态(D3D9 D3DSAMP_* 数值; D3D8 无 sampler state → 映射到 D3DTSS_*) ----
// D3D9 D3DSAMP_: ADDRESSU=1, ADDRESSV=2, ADDRESSW=3, BORDERCOLOR=4, MAGFILTER=5,
//   MINFILTER=6, MIPFILTER=7, MIPMAPLODBIAS=8, MAXMIPLEVEL=9, MAXANISOTROPY=10, SRGBTEXTURE=11。
// D3D8 D3DTSS_ 对应: ADDRESSU=13, ADDRESSV=14, ADDRESSW=15, BORDERCOLOR=16, MAGFILTER=17,
//   MINFILTER=18, MIPFILTER=19, MIPMAPLODBIAS=20, MAXMIPLEVEL=21, MAXANISOTROPY=22。
// (SRGBTEXTURE 等 D3D9 专属 → D3D8 返回失败)
static const dword g_samp_state_to_tss[11] = { 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 0 };

// 按后端分发: D3D9 走 sampler state(可编程 shader 采样器的正规控制, 读写对称),
// D3D8 映射回 texture stage state(固定管线采样状态挂 stage)。
static HRESULT set_sampler_state_cfg(dword s, dword samp_state, dword v)
{
    if (d3d::version() == d3d::V9)
        return d3d::set_sampler_state(s, samp_state, v);
    if (samp_state == 0 || samp_state > 11 || g_samp_state_to_tss[samp_state - 1] == 0)
        return E_FAIL;
    return d3d::set_tex_stage_state(s, g_samp_state_to_tss[samp_state - 1], v);
}
static HRESULT get_sampler_state_cfg(dword s, dword samp_state, dword* v)
{
    if (d3d::version() == d3d::V9)
        return d3d::get_sampler_state(s, samp_state, v);
    if (samp_state == 0 || samp_state > 11 || g_samp_state_to_tss[samp_state - 1] == 0)
        return E_FAIL;
    return d3d::get_tex_stage_state(s, g_samp_state_to_tss[samp_state - 1], v);
}

// 显式 per-stage 过滤/寻址标记: 由 gpu_set_texfilter_ext / gpu_set_texrepeat_ext /
// gpu_set_sampler_state_ext 写入, 全局 texture_set_interpolation / texture_set_repeat
// 写完所有 stage 后按原值回放一次并清标记, 显式设置优先于全局状态。
static constexpr int SAMP_EXPLICIT_STAGES = 8;
static constexpr int SAMP_EXPLICIT_STATES = 12;
static bool  g_samp_explicit_on[SAMP_EXPLICIT_STAGES][SAMP_EXPLICIT_STATES];
static dword g_samp_explicit_val[SAMP_EXPLICIT_STAGES][SAMP_EXPLICIT_STATES];

static bool samp_state_global_overridable(dword state)
{
    return state == 1 || state == 2 || state == 5 || state == 6;
}

static void mark_sampler_explicit(dword s, dword state, dword value)
{
    if (s >= SAMP_EXPLICIT_STAGES || !samp_state_global_overridable(state))
        return;
    g_samp_explicit_on[s][state] = true;
    g_samp_explicit_val[s][state] = value;
}

static void replay_sampler_explicit(dword state)
{
    for (dword s = 0; s < SAMP_EXPLICIT_STAGES && s < d3dcaps.max_tex_stages; ++s)
    {
        if (g_samp_explicit_on[s][state])
        {
            set_sampler_state_cfg(s, state, g_samp_explicit_val[s][state]);
            g_samp_explicit_on[s][state] = false;
        }
    }
}

exp_real gpu_set_texfilter_ext(double sampler, double filter)
{
    dword s = (dword)sampler;

    if (s >= d3dcaps.max_tex_stages)
        return gerror;

    dword f = D3DTEXF_POINT;
    switch ((int)filter)
    {
    case 1: f = D3DTEXF_LINEAR;     break;
    case 2: f = D3DTEXF_ANISOTROPIC; break;
    case 3: f = D3DTEXF_NONE;       break;
    default: f = D3DTEXF_POINT;     break;
    }

    // D3D9 下用 sampler state(D3DSAMP_MAGFILTER=5/MINFILTER=6), shader 采样器正规控制
    if ((D3D_OK == set_sampler_state_cfg(s, 5, f))
        && (D3D_OK == set_sampler_state_cfg(s, 6, f)))
    {
        mark_sampler_explicit(s, 5, f);
        mark_sampler_explicit(s, 6, f);
        return gtrue;
    }

    return gfalse;
}

// 采样器寻址/循环(GMS2 gpu_set_texrepeat_ext, 扩展 h/v 双轴 + border 色)。
// h/v: 0 → clamp(D3DTADDRESS_CLAMP), 否则透传 D3DTADDRESS_* 值(WRAP=1/MIRROR=2/CLAMP=3/BORDER=4)。
// border_col 为 GM 颜色。
exp_real gpu_set_texrepeat_ext(double sampler, double h, double v, double border_col)
{
    dword s = (dword)sampler;

    if (s >= d3dcaps.max_tex_stages)
        return gerror;

    dword u = (dword)h, w = (dword)v;
    if (u == 0) u = D3DTADDRESS_CLAMP;   // 0 = clamp
    if (w == 0) w = D3DTADDRESS_CLAMP;

    // D3D9: D3DSAMP_ADDRESSU=1/ADDRESSV=2/BORDERCOLOR=4
    HRESULT hr = set_sampler_state_cfg(s, 1, u);
    if (SUCCEEDED(hr)) hr = set_sampler_state_cfg(s, 2, w);
    if (SUCCEEDED(hr)) hr = set_sampler_state_cfg(s, 4, col_d3d((int)border_col, 1.0));
    if (SUCCEEDED(hr))
    {
        mark_sampler_explicit(s, 1, u);
        mark_sampler_explicit(s, 2, w);
        return gtrue;
    }
    return gfalse;
}

// 各向异性过滤级别(GMS2 gpu_set_tex_max_aniso_ext)。值: 1,2,4,8,16。1=无, 默认 1。
exp_real gpu_set_tex_max_aniso_ext(double sampler, double maxaniso)
{
    dword s = (dword)sampler;

    if (s >= d3dcaps.max_tex_stages)
        return gerror;

    // D3D9: D3DSAMP_MAXANISOTROPY=10
    d3dcheck(set_sampler_state_cfg(s, 10,
        (dword)std::min((dword)maxaniso, d3dcaps.max_aniso)));
}

// Mip 过滤(GMS2 gpu_set_tex_mip_filter_ext)。0=none/1=point/3=linear。
exp_real gpu_set_tex_mip_filter_ext(double sampler, double filter)
{
    dword s = (dword)sampler;

    if (s >= d3dcaps.max_tex_stages)
        return gerror;

    // D3D9: D3DSAMP_MIPFILTER=7
    d3dcheck(set_sampler_state_cfg(s, 7, (dword)filter));
}

// border 寻址模式颜色(D3D 扩展, GMS2 无对等)。tex_wrap_border(4) 模式用。
exp_real gpu_set_tex_border_ext(double sampler, double col, double alpha)
{
    dword s = (dword)sampler;

    if (s >= d3dcaps.max_tex_stages)
        return gerror;

    // D3D9: D3DSAMP_BORDERCOLOR=4
    d3dcheck(set_sampler_state_cfg(s, 4, col_d3d((int)col, alpha)));
}

// ============================================================================
// 通用采样器状态(D3D 扩展, GMS2 无对等): 完整开放 D3D9 D3DSAMP_* / D3D8 对应 D3DTSS_*
// ============================================================================

// gpu_set_sampler_state_ext(sampler, state, value): 设置采样器任意状态。
// state(D3DSAMP_ 值): ADDRESSU=1, ADDRESSV=2, ADDRESSW=3, BORDERCOLOR=4, MAGFILTER=5,
//   MINFILTER=6, MIPFILTER=7, MIPMAPLODBIAS=8, MAXMIPLEVEL=9, MAXANISOTROPY=10, SRGBTEXTURE=11。
// value: 对应状态值(filter: NONE=0/POINT=1/LINEAR=3/ANISOTROPIC=4;
//   address: WRAP=1/MIRROR=2/CLAMP=3/BORDER=4)。D3D8 下映射到 D3DTSS_*, 专属状态失败。
exp_real gpu_set_sampler_state_ext(double sampler, double state, double value)
{
    dword s = (dword)sampler;
    if (s >= d3dcaps.max_tex_stages) return gerror;
    HRESULT hr = set_sampler_state_cfg(s, (dword)state, (dword)value);
    if (SUCCEEDED(hr))
    {
        mark_sampler_explicit(s, (dword)state, (dword)value);
        return gtrue;
    }
    return gfalse;
}

exp_real gpu_get_sampler_state_ext(double sampler, double state)
{
    dword s = (dword)sampler;
    if (s >= d3dcaps.max_tex_stages) return gerror;
    dword v = 0;
    HRESULT hr = get_sampler_state_cfg(s, (dword)state, &v);
    return SUCCEEDED(hr) ? (double)v : gerror;
}

// ============================================================================
// GM8 纹理状态桥接
// 原生状态函数只写 stage0; 调用后补齐其余 stage 的采样器状态, 让 GMGraphic
// 的 sampler 路径与图集绘制共享同一份状态。显式设置过过滤/寻址的 stage
// 在全局写入后按原值回放并清标记。
// ============================================================================

static void sampler_state_all_stages(dword samp_state, dword value)
{
    for (dword s = 0; s < d3dcaps.max_tex_stages; ++s)
        set_sampler_state_cfg(s, samp_state, value);
}

exp_real texture_state_set_interpolation(double linear)
{
    try
    {
        bool v = linear != 0.0;
        gm::texture_set_interpolation(v);
        dword f = v ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        sampler_state_all_stages(5, f);   // MAGFILTER
        sampler_state_all_stages(6, f);   // MINFILTER
        replay_sampler_explicit(5);
        replay_sampler_explicit(6);
        return gtrue;
    }
    simple_catch("texture_state_set_interpolation", gerror)
}

exp_real texture_state_set_blending(double blend)
{
    try
    {
        // GM8 原生设置 stage0 的纹理阶段混合操作, 图集批不覆盖这些状态
        gm::texture_set_blending(blend != 0.0);
        return gtrue;
    }
    simple_catch("texture_state_set_blending", gerror)
}

exp_real texture_state_set_repeat(double repeat)
{
    try
    {
        bool v = repeat != 0.0;
        gm::texture_set_repeat(v ? 1.0 : 0.0);
        dword mode = v ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP;
        sampler_state_all_stages(1, mode);   // ADDRESSU
        sampler_state_all_stages(2, mode);   // ADDRESSV
        replay_sampler_explicit(1);
        replay_sampler_explicit(2);
        return gtrue;
    }
    simple_catch("texture_state_set_repeat", gerror)
}

// 虚拟 ID 解析到所属图集纹理; 空白帧返回 true 且 blank=true, 无效返回 false。
static bool resolve_virtual_atlas_texture(double texid, bool& blank)
{
    blank = false;
    auto it = game_textures.find((uint)texid);
    if (it == game_textures.end())
        return false;
    if (it->second == nullptr)
    {
        blank = true;
        return true;
    }
    auto img_it = game_images.find(it->second->image_id);
    if (img_it == game_images.end() || img_it->second == nullptr)
        return false;
    auto atlas_it = game_texture_atlas.find(img_it->second->atlas_id);
    if (atlas_it == game_texture_atlas.end() || atlas_it->second == nullptr)
        return false;
    return atlas_it->second->texture != nullptr;
}

exp_real texture_state_preload(double texid)
{
    try
    {
        if (texid < 0.0)
            return gerror;
        if (texid < (double)TEXTURE_START_POSITION)
        {
            gm::texture_preload((int)texid);
            return gtrue;
        }
        bool blank = false;
        if (!resolve_virtual_atlas_texture(texid, blank))
            return gerror;
        // 图集纹理常驻显存, 空白帧没有纹理, 两者都无需预加载
        return gtrue;
    }
    simple_catch("texture_state_preload", gerror)
}

exp_real texture_state_set_priority(double texid, double prio)
{
    try
    {
        if (texid < 0.0)
            return gerror;
        if (texid < (double)TEXTURE_START_POSITION)
        {
            gm::texture_set_priority((int)texid, (int)prio);
            return gtrue;
        }
        bool blank = false;
        if (!resolve_virtual_atlas_texture(texid, blank))
            return gerror;
        // 图集纹理不参与 GM8 纹理缓存优先级表, 安全空操作
        return gtrue;
    }
    simple_catch("texture_state_set_priority", gerror)
}

// ============================================================================
// Fog(GMS2 的 gpu_set_fog, 扩展 mode/density 保留 D3D 控制)
// ============================================================================

// 合并旧 d3d_set_fog_* 为 gpu_set_fog: mode 0=线性(start/end)/1=exp/2=exp2(density)。
// GML 传 4 参时补 mode=0, density=0 → 线性 fog, 兼容 GMS2 gpu_set_fog。
exp_real gpu_set_fog(double enable, double color, double start, double end, double mode, double density)
{
    int m = (int)mode;
    if (m == 1)      m = D3DFOG_EXP;
    else if (m == 2) m = D3DFOG_EXP2;
    else             m = D3DFOG_LINEAR;   // 0 / 其它 → 线性

    float s = (float)start, e = (float)end, d = (float)clamp(density, 0, 1);

    HRESULT hr = d3d::set_render_state(D3DRS_FOGENABLE, (enable > 0.0));
    if (SUCCEEDED(hr)) hr = d3d::set_render_state(D3DRS_FOGCOLOR, col_d3d((int)color, 0.0));
    if (SUCCEEDED(hr)) hr = d3d::set_render_state(D3DRS_FOGTABLEMODE, (DWORD)m);
    if (SUCCEEDED(hr)) hr = d3d::set_render_state(D3DRS_FOGSTART, d3dvar(s));
    if (SUCCEEDED(hr)) hr = d3d::set_render_state(D3DRS_FOGEND, d3dvar(e));
    if (SUCCEEDED(hr)) hr = d3d::set_render_state(D3DRS_FOGDENSITY, d3dvar(d));
    return SUCCEEDED(hr) ? gtrue : gfalse;
}

// ============================================================================
// Points
// ============================================================================

// Set drawing size for point primitives.
exp_real d3d_set_point_size(double size)
{
    float x = (float)clamp(size, 1.0, d3dcaps.max_point_size);
    d3dcrs(D3DRS_POINTSIZE, d3dvar(x));
}

// Set size clamp, useful for scaled points in 3D mode. Defaults to 1.
exp_real d3d_set_point_size_min(double size)
{
    float x = (float)clamp(size, 1.0, d3dcaps.max_point_size);
    d3dcrs(D3DRS_POINTSIZE_MIN, d3dvar(x));
}

// Set size clamp.  Defaults to 64.
exp_real d3d_set_point_size_max(double size)
{
    float x = (float)clamp(size, 1.0, d3dcaps.max_point_size);
    d3dcrs(D3DRS_POINTSIZE_MAX, d3dvar(x));
}

// Enable point scaling. This scales points based on their distance from the camera.
exp_real d3d_set_point_scale(double state)
{
    d3dcrs(D3DRS_POINTSCALEENABLE, (state > 0.0));
}

// Configure point scaling formula.  Defaults to (1,0,0).
// The formula is:
// size * sqrt(1/( ceof1 + (coef2*distancetocamera) + (coef3*sqr(distancetocamera)) ))
exp_real d3d_set_point_scale_coef(double coef1, double coef2, double coef3)
{
    dword a, b, c;
    float ca, cb, cc;

    ca = (float)abs(coef1);
    cb = (float)abs(coef2);
    cc = (float)abs(coef3);

    a = d3drs(D3DRS_POINTSCALE_A, d3dvar(ca));
    b = d3drs(D3DRS_POINTSCALE_B, d3dvar(cb));
    c = d3drs(D3DRS_POINTSCALE_C, d3dvar(cc));
    return (double)(a == D3D_OK && b == D3D_OK && c == D3D_OK);
}

// When enabled, this causes point primitives to be drawn with textures applied.
exp_real d3d_set_point_sprite(double state)
{
    d3dcrs(D3DRS_POINTSPRITEENABLE, (state > 0.0));
}

// ============================================================================
// Render control(GMS2 gpu_* 系列)
// ============================================================================

// 颜色写掩码(GMS2 gpu_set_colorwriteenable)。enable 总开关; 关闭时全部禁止写。
// 各通道独立开/关, 全部启用时全开。默认全开。
exp_real gpu_set_colorwriteenable(double enable, double r, double g, double b, double a)
{
    if (!(d3dcaps.prim_misc_caps & D3DPMISCCAPS_COLORWRITEENABLE))
        return gfalse;

    if (enable > 0.0)
    {
        dword mask[4]{};
        mask[0] = (r > 0.0) ? D3DCOLORWRITEENABLE_RED : 0;
        mask[1] = (g > 0.0) ? D3DCOLORWRITEENABLE_GREEN : 0;
        mask[2] = (b > 0.0) ? D3DCOLORWRITEENABLE_BLUE : 0;
        mask[3] = (a > 0.0) ? D3DCOLORWRITEENABLE_ALPHA : 0;
        d3dcrs(D3DRS_COLORWRITEENABLE, mask[0] | mask[1] | mask[2] | mask[3]);
    }
    else
        d3dcrs(D3DRS_COLORWRITEENABLE, 0);
}

// Z 缓冲写入(GMS2 gpu_set_zwriteenable)。默认启用; 关闭可防止覆盖 z-buffer。
exp_real gpu_set_zwriteenable(double enable) { d3dcrs(D3DRS_ZWRITEENABLE, (enable > 0.0)); }

// Z 测试开关(GMS2 gpu_set_ztestenable)。
exp_real gpu_set_ztestenable(double enable) { d3dcrs(D3DRS_ZENABLE, (enable > 0.0)); }

// Z 测试比较函数(GMS2 gpu_set_ztestfunc)。用 cmp_ 常量, 默认 <=。
exp_real gpu_set_ztestfunc(double func)
{
    if (!(d3dcaps.raster_caps & D3DPRASTERCAPS_ZTEST))
        return gfalse;

    d3dcrs(D3DRS_ZFUNC, (dword)func);
}

// Alpha 测试开关(GMS2 gpu_set_alphatestenable)。
exp_real gpu_set_alphatestenable(double enable) { d3dcrs(D3DRS_ALPHATESTENABLE, (enable > 0.0)); }

// Alpha 测试参考值 0-255(GMS2 gpu_set_alphatestref)。低于此值的像素不绘制。
exp_real gpu_set_alphatestref(double ref) { d3dcrs(D3DRS_ALPHAREF, (dword)clamp(ref, 0.0, 255.0)); }

// Alpha 测试比较函数(D3D 扩展, GMS2 无)。用 cmp_ 常量。
exp_real gpu_set_alphatestfunc(double func) { d3dcrs(D3DRS_ALPHAFUNC, (dword)func); }

// 深度偏移(GMS2 gpu_set_depth), 避免 z-fighting。整数 0-16, 默认 0。
// D3D9 已无 D3DRS_ZBIAS, 直传会 INVALIDCALL 静默失效; V9 映射到 D3DRS_DEPTHBIAS
// (按 16 位深度量子换算, 语义与 D3D8 ZBIAS 同向), V8 保持 ZBIAS 原语义。
exp_real gpu_set_depth(double depth)
{
    double d = clamp(depth, 0.0, 16.0);
    if (d3d::version() == d3d::V9)
    {
        float bias = (float)(d / 65535.0);
        d3dcrs(183 /*D3DRS_DEPTHBIAS*/, d3dvar(bias));
    }
    else
    {
        d3dcrs(D3DRS_ZBIAS, (uint)floor(d));
    }
}

// 多边形填充模式: point/wireframe/solid(GMS2 gpu_set_fillmode)。默认 solid。
exp_real gpu_set_fillmode(double mode) { d3dcrs(D3DRS_FILLMODE, (dword)mode); }

// 自动归一化法线。解决模型缩放时亮度变化。
exp_real gpu_set_normal_auto(double state)
{
    d3dcrs(D3DRS_NORMALIZENORMALS, (state > 0.0));
}

// ============================================================================
// Primitives
// ============================================================================

static bool g_vbuff_snapshot_uv = false;   // 当前批是否应用 stage UV 变换
static bool g_flushing_atlas = false;      // 防止 vertex::end 与 atlas::end_draw 互调递归
static float g_vbuff_uv[8][6];             // vertex::begin 时刻的 stage UV 变换快照
static bool g_vbuff_uv_identity[8];        // 快照 stage 是否为单位阵
static bool g_vbuff_pending_vertex = false; // 非自动递增路径: 当前槽是否已写入顶点

static void flush_atlas_batch()
{
    if (g_flushing_atlas)
        return;
    g_flushing_atlas = true;
    try
    {
        atlas::end_draw();
    }
    catch (...)
    {
        g_flushing_atlas = false;
        throw;
    }
    g_flushing_atlas = false;
}

static bool primitive_from_gm(double primitive, D3DPRIMITIVETYPE& prim)
{
    switch ((int)primitive)
    {
        case 1: prim = D3DPT_POINTLIST; return true;
        case 2: prim = D3DPT_LINELIST; return true;
        case 3: prim = D3DPT_LINESTRIP; return true;
        case 4: prim = D3DPT_TRIANGLELIST; return true;
        case 5: prim = D3DPT_TRIANGLESTRIP; return true;
        case 6: prim = D3DPT_TRIANGLEFAN; return true;
        default: return false;
    }
}

// 把快照的 stage UV 变换应用到当前批顶点; 只处理非单位阵 stage。
static void apply_stage_uv_transforms(uint count)
{
    if (!g_vbuff_snapshot_uv)
        return;
    if (vbuff_use_ext)
    {
        for (uint i = 0; i < count && i < vb_count; ++i)
        {
            vert_ext& v = vbuff_ext_int[i];
            for (int s = 0; s < 8; ++s)
            {
                if (g_vbuff_uv_identity[s])
                    continue;
                const float* m = g_vbuff_uv[s];
                float u = v.uv[s * 2];
                float w = v.uv[s * 2 + 1];
                v.uv[s * 2] = m[0] * u + m[1] * w + m[4];
                v.uv[s * 2 + 1] = m[2] * u + m[3] * w + m[5];
            }
        }
    }
    else if (!g_vbuff_uv_identity[0])
    {
        const float* m = g_vbuff_uv[0];
        for (uint i = 0; i < count && i < vb_count; ++i)
        {
            vert_default& v = vbuff_default_int[i];
            float u = v.uv[0];
            float w = v.uv[1];
            v.uv[0] = m[0] * u + m[1] * w + m[4];
            v.uv[1] = m[2] * u + m[3] * w + m[5];
        }
    }
}

// Begin drawing an extended primitive.
void vertex::begin(D3DPRIMITIVETYPE primitive, bool autoinc, bool clear_stages,
    bool snapshot_uv)
{
    // 先快照再冲刷: atlas::end_draw 会清空 stage 绑定表, 冲刷前取到的才是调用方绑定。
    if (snapshot_uv)
    {
        for (int s = 0; s < 8; ++s)
        {
            g_vbuff_uv_identity[s] = texture_stage_is_identity(s);
            texture_stage_get_uv_transform(s, g_vbuff_uv[s]);
        }
        flush_atlas_batch();
    }

    vbuff_c = 0;
    vbuff_autoinc = autoinc;
    vbuff_prim = primitive;
    vbuff_use_struct = false;
    g_vbuff_snapshot_uv = snapshot_uv;
    g_vbuff_pending_vertex = false;

    // 不整块清零缓冲(高频批重开下为纯浪费): 绘制只读 vbuff_c 以内的顶点, 字段由
    // 写入方全量负责(push_vertex_2d / vertex::add / draw_vertex_ext); 唯一例外是
    // end() 的 count+1 尾顶点, 提交时单槽清零。首帧缓冲为零初始化(BSS), 行为不变。

    if (clear_stages)
    {
        // 自定义 shader 激活时绑白兜底(空采样器在可编程 PS 下采样为黑);
        // 无 shader 保持清空 —— FFP 原语义, 传统渲染零改动。
        if (current_shader >= 0)
            texture_bind_white_stage0();
        else
            texture_clear_all();

        if (snapshot_uv)
            for (int s = 0; s < 8; ++s)
                g_vbuff_uv_identity[s] = true;
    }
}

exp_real d3d_primitive_begin_ext(double primitive, double textured)
{
    try
    {
        D3DPRIMITIVETYPE prim = D3DPT_POINTLIST;
        if (!primitive_from_gm(primitive, prim))
            return gerror;

        vbuff_use_ext = true;
        vertex::begin(prim, textured < 0.5, textured >= 0.5, true);
        return gtrue;
    }
    simple_catch("d3d_primitive_begin_ext", gerror)
}

// 绑定纹理到 stage0 后开始带纹理扩展图元。
// 不清空其它 stage, 保留 shader 采样器绑定; apply_uv 为真时虚拟纹理的 UV 变换由 end() 自动应用,
// 为假时以单位阵绑定, 顶点 UV 原样透传 (shader 把 TEXCOORD0 当语义数据时用)。
static gm_real d3d_primitive_begin_ext_texture_impl(double primitive, double texid, bool apply_uv)
{
    try
    {
        D3DPRIMITIVETYPE prim = D3DPT_POINTLIST;
        if (!primitive_from_gm(primitive, prim))
            return gerror;
        if (set_stage_impl(0, texid, apply_uv) < 0.0)
            return gerror;

        vbuff_use_ext = true;
        vertex::begin(prim, false, false, true);
        return gtrue;
    }
    simple_catch("d3d_primitive_begin_ext_texture", gerror)
}

exp_real d3d_primitive_begin_ext_texture(double primitive, double texid)
{
    return d3d_primitive_begin_ext_texture_impl(primitive, texid, true);
}

exp_real d3d_primitive_begin_ext_texture_raw(double primitive, double texid)
{
    return d3d_primitive_begin_ext_texture_impl(primitive, texid, false);
}

exp_real d3d_use_ext_vertex_format(gm_real use)
{
    bool use_ext = use > 0.5;
    if (vbuff_use_ext != use_ext)
    {
        atlas::end_draw();
        vbuff_use_ext = use_ext;
    }
    return gtrue;
}

// Position, normal, diffuse/specular color and alpha.
void vertex::add(float x, float y, float z, float nx, float ny, float nz, uint col, uint speccol)
{
    vbuff_ext_int[vbuff_c].x = x;
    vbuff_ext_int[vbuff_c].y = y;
    vbuff_ext_int[vbuff_c].z = z;
    vbuff_ext_int[vbuff_c].nx = nx;
    vbuff_ext_int[vbuff_c].ny = ny;
    vbuff_ext_int[vbuff_c].nz = nz;
    vbuff_ext_int[vbuff_c].c = col;
    vbuff_ext_int[vbuff_c].s = speccol;
    g_vbuff_pending_vertex = true;

    if (vbuff_autoinc)
        vbuff_c++;
}

exp_real d3d_vertex_ext(double x, double y, double z, double nx, double ny, double nz,
    double col, double alpha, double speccol, double specalpha)
{
    vertex::add((float)x, (float)y, (float)z, (float)nx, (float)ny, (float)nz,
        col_d3d((int)col, alpha), col_d3d((int)speccol, specalpha));

    return gtrue;
}

// Set vertex texture coordinates.
// There are eight sets indexed 0-7, one for each texture stage.
void vertex::add_tex(uint stage, float xtex, float ytex)
{
    if (stage < 0) stage = 0;
    else if (stage > 7) stage = 7;

    uint ind = (uint)(stage * 2);

    vbuff_ext_int[vbuff_c].uv[ind] = xtex;
    vbuff_ext_int[vbuff_c].uv[ind + 1] = ytex;
    g_vbuff_pending_vertex = true;
}

exp_real d3d_vertex_ext_tex(double stage, double xtex, double ytex)
{
    vertex::add_tex((uint)stage, (float)xtex, (float)ytex);
    return gtrue;
}

// Call when finished with the current vertex to start defining the next one.
// Only required for textured primitives.
void vertex::next()
{
    if (vbuff_autoinc)
    {
        gm::show_error("d3d_vertex_ext_next() is called automatically for untextured"
            "extended primitives.", false);
    }
    vbuff_c++;
    g_vbuff_pending_vertex = false;
}

exp_real d3d_vertex_ext_next()
{
    vertex::next();
    return gtrue;
}

// Draw the primitive.
void vertex::end()
{
    try
    {
        if (g_vbuff_snapshot_uv)
            flush_atlas_batch();

        uint count = vbuff_c;
        if (!vbuff_autoinc && !vbuff_use_struct)
        {
            // count+1 语义: 最后写过顶点则保留该槽; 刚 next 过则清零空槽保持全零行为。
            if (!g_vbuff_pending_vertex && vbuff_c < vb_count)
            {
                if (vbuff_use_ext)
                    std::memset(&vbuff_ext_int[vbuff_c], 0, sizeof(vert_ext));
                else
                    std::memset(&vbuff_default_int[vbuff_c], 0, sizeof(vert_default));
            }
            count += 1;
        }

        if (count < 1)
            return;

        uint prims = 0;

        switch (vbuff_prim)
        {
            case D3DPT_POINTLIST:     prims = count; break;
            case D3DPT_LINELIST:      prims = count / 2; break;
            case D3DPT_LINESTRIP:     prims = count - 1; break;
            case D3DPT_TRIANGLELIST:  prims = count / 3; break;
            case D3DPT_TRIANGLESTRIP: prims = count - 2; break;
            case D3DPT_TRIANGLEFAN:   prims = count - 2; break;
            default: throw std::runtime_error("Unknown primitive type."); break;
        }

        if (prims < 1)
            return;

        apply_stage_uv_transforms(count);

        if (!vbuff_usevs)
        {
            // 设备上挂着 PS 时必须走透传 VS: ps_3_0 不经 vs_3_0 喂数据则顶点色/UV
            // 读 0, 合法状态但整批输出全透明。g_vs_needed 只是 CPU 侧标志, 在设备
            // 状态落地前更新, 冲刷落入该窗口时以设备真值为准(device_ps_bound)。
            if (is_d3d9() && (g_vs_needed || device_ps_bound()))
            {
                D3DCheck(d3d::set_vertex_shader_passthrough(
                    vbuff_use_ext ? d3d::VERT_EXT : d3d::VERT_DEFAULT), 3);
            }
            else
                D3DCheck(d3d::set_vertex_shader(true, vbuff_use_ext ? fvf_ext : fvf_default, 0), 3);
        }

        if (vbuff_use_ext)
        {
            D3DCheck(d3d::draw_primitive_up((DWORD)vbuff_prim, prims, vbuff_ext_int,
                sizeof(vert_ext)), 4);
        }
        else
        {
            D3DCheck(d3d::draw_primitive_up((DWORD)vbuff_prim, prims, vbuff_default_int,
                sizeof(vert_default)), 4);
        }

        vbuff_c = 0;
    }
    transpond_catch("vertex::end()")
}

exp_real d3d_primitive_end_ext()
{
    try
    {
        vertex::end();
        vbuff_use_ext = false;
        return gtrue;
    }
    simple_catch("d3d_primitive_end_ext", gerror)
}

// 2D equivalent.
exp_real draw_primitive_begin_ext(double primitive, double textured)
{
    return d3d_primitive_begin_ext(primitive, textured);
}

// 2D equivalent.
exp_real draw_primitive_begin_ext_texture(double primitive, double texid)
{
    return d3d_primitive_begin_ext_texture(primitive, texid);
}

// 2D equivalent, stage0 按单位阵绑定 (不烘焙图集 UV 变换)。
exp_real draw_primitive_begin_ext_texture_raw(double primitive, double texid)
{
    return d3d_primitive_begin_ext_texture_raw(primitive, texid);
}

// 2D equivalent.
// 缓冲不再整块清零后, 2D 版显式补写 z 与法线(FFP 裁剪/光照/镜面行为不变)。
exp_real draw_vertex_ext(double x, double y, double col, double alpha,
    double speccol, double specalpha)
{
    vbuff_ext_int[vbuff_c].x = (float)x;
    vbuff_ext_int[vbuff_c].y = (float)y;
    vbuff_ext_int[vbuff_c].z = 0;
    vbuff_ext_int[vbuff_c].nx = 0;
    vbuff_ext_int[vbuff_c].ny = 0;
    vbuff_ext_int[vbuff_c].nz = 0;

    vbuff_ext_int[vbuff_c].c = col_d3d((int)col, alpha);
    vbuff_ext_int[vbuff_c].s = col_d3d((int)speccol, specalpha);
    g_vbuff_pending_vertex = true;

    if (vbuff_autoinc)
        vbuff_c++;

    return gtrue;
}

// 2D equivalent.
exp_real draw_vertex_ext_tex(double stage, double xtex, double ytex)
{
    return d3d_vertex_ext_tex(stage, xtex, ytex);
}

// 2D equivalent.
exp_real draw_vertex_ext_next() { return d3d_vertex_ext_next(); }

// 2D equivalent.
exp_real draw_primitive_end_ext() { return d3d_primitive_end_ext(); }

// ============================================================================
// 用户 shader 字节码缓存 + 异步编译工作流 (DX9 专属; asm 不支持缓存)
// ============================================================================

namespace
{
    // 聚合缓存 magic: "USCB"(User Shader Cache Bundle), 小端字节 'U','S','C','B'
    constexpr unsigned kUsrCacheMagic = 0x42435355u;

    // 聚合缓存文件: magic(4) + key_hash(8) + vs_len(4) + ps_len(4) + vs bytes + ps bytes
    // vs_len/ps_len == 0 → 该阶段 passthrough(未创建)。vs+ps 双空 = 非法。
    struct BundleFile
    {
        xxh::hash64_t key = 0;
        unsigned vs_len = 0, ps_len = 0;
        std::vector<BYTE> vs, ps;
    };

    // key = XXH64(src | vs_profile | vs_entry | ps_profile | ps_entry | include_digest)
    // 空 entry 规范化为 mainVS/mainPS(与 shader_create 默认入口一致)。
    // 注意: 仅用于 key/哈希; 编译时仍按原始 entry(空 = 默认入口 passthrough 逻辑)。
    // 末段为 #include VFS 摘要: 主源码未变但包含文件变了也能使缓存失效。
    std::string shader_cache_key(const std::string& src, const char* vs_entry, const char* ps_entry)
    {
        std::string vs = (vs_entry && vs_entry[0]) ? vs_entry : "mainVS";
        std::string ps = (ps_entry && ps_entry[0]) ? ps_entry : "mainPS";
        return src + "|" + vs_profile() + "|" + vs + "|" + ps_profile() + "|" + ps
             + "|" + d3d::include_digest();
    }

    std::string hash_hex(xxh::hash64_t h)
    {
        char buf[17];
        std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
        return std::string(buf);
    }

    bool shader_cache_read_file(const std::string& path, BundleFile& out)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        unsigned magic = 0;
        if (!f.read(reinterpret_cast<char*>(&magic), 4) || magic != kUsrCacheMagic
            || !f.read(reinterpret_cast<char*>(&out.key), 8)
            || !f.read(reinterpret_cast<char*>(&out.vs_len), 4)
            || !f.read(reinterpret_cast<char*>(&out.ps_len), 4)
            || out.vs_len >= (1u << 20) || out.ps_len >= (1u << 20)
            || (out.vs_len == 0 && out.ps_len == 0))
            return false;
        out.vs.resize(out.vs_len);
        out.ps.resize(out.ps_len);
        if (out.vs_len && !f.read(reinterpret_cast<char*>(out.vs.data()), out.vs_len)) return false;
        if (out.ps_len && !f.read(reinterpret_cast<char*>(out.ps.data()), out.ps_len)) return false;
        return true;
    }

    void shader_cache_write_bundle(const std::string& path, xxh::hash64_t key_hash,
                                   const std::vector<BYTE>& vs, const std::vector<BYTE>& ps)
    {
        std::string dir = path;
        auto pos = dir.find_last_of("\\/");
        if (pos != std::string::npos)
            CreateDirectoryA(dir.substr(0, pos).c_str(), nullptr);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) return;
        unsigned magic = kUsrCacheMagic;
        unsigned vs_len = (unsigned)vs.size(), ps_len = (unsigned)ps.size();
        f.write(reinterpret_cast<const char*>(&magic), 4);
        f.write(reinterpret_cast<const char*>(&key_hash), 8);
        f.write(reinterpret_cast<const char*>(&vs_len), 4);
        f.write(reinterpret_cast<const char*>(&ps_len), 4);
        if (vs_len) f.write(reinterpret_cast<const char*>(vs.data()), vs_len);
        if (ps_len) f.write(reinterpret_cast<const char*>(ps.data()), ps_len);
    }

    // 纯编译单阶段(不建设备对象/常量表): 返回 1=真阶段, 0=passthrough; 真错误抛异常。
    // entry 为空 → 默认入口逻辑(源里没有 fallback 名字即 passthrough);
    // entry 显式给出但源里没有 → X3501 在默认入口下也按 passthrough 处理(与 shader_create 一致)。
    // src_name 非空时纳入错误头, 供多文件工作流定位出错文件。
    int compile_hlsl_bytecode(const char* src, const char* entry, const char* fallback,
                              const char* profile, std::vector<BYTE>& code,
                              const char* src_name = nullptr)
    {
        const char* use = (entry && entry[0]) ? entry : nullptr;
        bool default_entry = (use == nullptr);
        if (!use)
        {
            if (!strstr(src, fallback)) return 0;
            use = fallback;
        }

        void* table = nullptr;
        std::string err;
        if (FAILED(d3d::compile_hlsl(src, strlen(src), use, profile, code, &table, &err)))
        {
            if (table) d3d::release(table);
            if (default_entry &&
                (strstr(err.c_str(), "X3501") || strstr(err.c_str(), "entrypoint not found")))
                return 0;
            std::string head = src_name && src_name[0] ? std::string(src_name) + ", " : "";
            throw std::runtime_error("Shader compile error (" + head + std::string(profile)
                + ", entry " + use + "):\r\n\r\n" + format_shader_error(err, src));
        }
        if (table) d3d::release(table);
        return 1;
    }
}

// ---- 异步编译工作流 ----
namespace
{
    struct ShaderJob
    {
        std::string src;
        std::string name;   // 缓存文件名(不含路径), 已消毒
        // 非空 = 内部编译任务(如 gpart): 在 worker 线程执行, 参数为工作流 cache_path。
        // 置空 = 常规用户 shader 任务(用 src + 工作流入口编译)。
        std::function<void(const std::string& cache_path)> internal;
    };

    struct CompileWorkflow
    {
        std::string cache_path;
        std::string vs_entry, ps_entry;
        std::vector<ShaderJob> jobs;
        std::atomic<bool> started{ false };
        std::atomic<int> done{ 0 };
        std::atomic<bool> finished{ false };
        std::atomic<bool> any_error{ false };
        std::string error;   // 首个错误; finished.store(release) 之前写入
    };

    std::mutex g_wf_mtx;
    std::condition_variable g_wf_cv;
    CompileWorkflow* g_wf_pending = nullptr;   // 已声明完成、待 worker 取走的批
    CompileWorkflow* g_wf_active = nullptr;    // 当前工作流(begin 创建, 下次 begin 回收)
    std::thread g_wf_thread;
    bool g_wf_stop = false;

    bool wf_name_valid(const std::string& name)
    {
        // 只拒路径分隔符/危险字符与穿越; 点号合法(如 "Gray.hlsl")。
        if (name.empty() || name.size() > 64) return false;
        if (name == "." || name == "..") return false;
        for (char c : name)
            if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"'
                || c == '<' || c == '>' || c == '|' || c == ' ')
                return false;
        return true;
    }

    void shader_worker_write(const CompileWorkflow* wf, const ShaderJob& job, std::string& err)
    {
        try
        {
            if (job.internal)
            {
                job.internal(wf->cache_path);   // 内部任务(gpart 等): 自行 hash 分支 + 写缓存
                return;
            }

            std::vector<BYTE> vs, ps, code;
            if (compile_hlsl_bytecode(job.src.c_str(), wf->vs_entry.c_str(), "mainVS",
                                      vs_profile(), code, job.name.c_str()) > 0)
                vs = std::move(code);
            if (compile_hlsl_bytecode(job.src.c_str(), wf->ps_entry.c_str(), "mainPS",
                                      ps_profile(), code, job.name.c_str()) > 0)
                ps = std::move(code);
            if (vs.empty() && ps.empty())
            {
                err = "Shader has no VS/PS stage (entry not found): " + job.name;
                return;
            }
            const std::string key = shader_cache_key(job.src, wf->vs_entry.c_str(), wf->ps_entry.c_str());
            const xxh::hash64_t h = xxh::xxhash<64>(key.data(), key.size());
            shader_cache_write_bundle(wf->cache_path + "\\" + job.name + ".bin", h, vs, ps);
        }
        catch (const std::exception& e)
        {
            err = std::string("shader_compile: ") + e.what();
        }
    }

    void shader_worker_process(CompileWorkflow* wf)
    {
        (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const size_t total = wf->jobs.size();
        for (size_t i = 0; i < total; ++i)
        {
            std::string err;
            shader_worker_write(wf, wf->jobs[i], err);
            if (!err.empty() && wf->error.empty())
                wf->error = std::move(err);
            wf->done.fetch_add(1, std::memory_order_relaxed);
        }
        if (!wf->error.empty())
            wf->any_error.store(true, std::memory_order_relaxed);
        wf->finished.store(true, std::memory_order_release);
        CoUninitialize();
    }

    void shader_worker_main()
    {
        for (;;)
        {
            CompileWorkflow* wf = nullptr;
            {
                std::unique_lock<std::mutex> lk(g_wf_mtx);
                g_wf_cv.wait(lk, [] { return g_wf_stop || g_wf_pending != nullptr; });
                if (g_wf_stop) return;
                wf = g_wf_pending;
                g_wf_pending = nullptr;
            }
            shader_worker_process(wf);
        }
    }
}

// 停止 worker(DllMain 卸载时调用)。join 前 worker 若正在编译会快速收尾(单次 ms 级)。
void shader_compile_shutdown()
{
    {
        std::lock_guard<std::mutex> lk(g_wf_mtx);
        g_wf_stop = true;
        g_wf_cv.notify_all();
    }
    if (g_wf_thread.joinable())
        g_wf_thread.join();
    delete g_wf_active;
    g_wf_active = nullptr;
}

// 计算聚合缓存 key 的 16 位 hex 串(GML 端新鲜度比对用)。
exp_str shader_get_hash(const char* src, const char* vs_entry, const char* ps_entry)
{
    try
    {
        const std::string key = shader_cache_key(src ? src : "", vs_entry, ps_entry);
        const xxh::hash64_t h = xxh::xxhash<64>(key.data(), key.size());
        return_string(hash_hex(h));
    }
    catch (...) { return_string(""); }
}

// 读缓存文件头里的 key 串; 缺失/损坏返回 ""。
exp_str shader_cache_hash(const char* path)
{
    try
    {
        BundleFile bf;
        if (shader_cache_read_file(path ? path : "", bf))
            return_string(hash_hex(bf.key));
        return_string("");
    }
    catch (...) { return_string(""); }
}

// 从缓存文件物化聚合 shader(GML 已用哈希分支保证新鲜; 这里只校验 magic/长度/非空)。
exp_real shader_create_cache(const char* path)
{
    ShaderBundle b;
    try
    {
        if (!is_d3d9()) return gerror;

        shader_workflow_wait_finished();   // 防 D3DX 常量表重建与 worker 并发(同 shader_create)

        BundleFile bf;
        if (!shader_cache_read_file(path ? path : "", bf))
            throw std::runtime_error("Shader cache file missing or corrupt: " +
                std::string(path ? path : ""));

        if (!bf.vs.empty())
        {
            void* table = nullptr;
            D3DCheck(d3d::constant_table_from_bytecode(bf.vs.data(), bf.vs.size(), &table), 1);
            b.vs_table = table;
            D3DCheck(d3d::create_vertex_shader(d3d::VERT_EXT, bf.vs.data(), nullptr, 0, &b.vs), 2);
        }
        if (!bf.ps.empty())
        {
            void* table = nullptr;
            D3DCheck(d3d::constant_table_from_bytecode(bf.ps.data(), bf.ps.size(), &table), 3);
            b.ps_table = table;
            D3DCheck(d3d::create_pixel_shader(bf.ps.data(), &b.ps), 4);
        }

        int id = shader_id_counter++;
        shaders.emplace(id, b);
        return (double)id;
    }
    shader_create_catch("shader_create_cache")
}

// 异步工作流: 创建一批(DX9 专属)。vs_entry/ps_entry 为空 = 用默认 mainVS/mainPS。
exp_real shader_compile_begin(const char* cache_path, const char* vs_entry, const char* ps_entry)
{
    try
    {
        if (!is_d3d9()) return gerror;
        if (g_wf_active && !g_wf_active->finished.load(std::memory_order_acquire))
            return gerror;   // 上一批未结束, 不允许并行声明

        delete g_wf_active;
        auto* wf = new CompileWorkflow();
        wf->cache_path = cache_path ? cache_path : "";
        wf->vs_entry = vs_entry ? vs_entry : "";
        wf->ps_entry = ps_entry ? ps_entry : "";
        g_wf_active = wf;
        return gtrue;
    }
    catch (...) { return gerror; }
}

// 追加一个源码到当前工作流(cache_name 仅为文件名, 消毒后使用)。
exp_real shader_compile_add(const char* src, const char* cache_name)
{
    try
    {
        if (!is_d3d9()) return gerror;
        if (!g_wf_active || g_wf_active->started.load()) return gerror;
        if (!src || !cache_name) return gerror;

        ShaderJob job;
        job.src = src;
        job.name = cache_name;
        if (!wf_name_valid(job.name)) return gerror;
        for (const auto& j : g_wf_active->jobs)
            if (j.name == job.name) return gerror;   // 批内重名

        g_wf_active->jobs.push_back(std::move(job));
        return gtrue;
    }
    catch (...) { return gerror; }
}

// 结束声明并启动异步编译(worker 线程惰性创建, 常驻到 DLL 卸载)。
exp_real shader_compile_end()
{
    try
    {
        if (!g_wf_active || g_wf_active->started.load()) return gerror;
        g_wf_active->started.store(true);

        std::lock_guard<std::mutex> lk(g_wf_mtx);
        if (g_wf_stop) return gerror;
        // 先建线程(若抛异常不污染 pending), 再挂载批
        if (!g_wf_thread.joinable())
            g_wf_thread = std::thread(shader_worker_main);
        g_wf_pending = g_wf_active;
        g_wf_cv.notify_all();
        return gtrue;
    }
    catch (...) { return gerror; }
}

// 进度: 0..1 进行中 / 1 成功(或无工作流/空批) / -1 有失败。
exp_real shader_compile_progress()
{
    if (!g_wf_active) return 1.0;
    if (!g_wf_active->finished.load(std::memory_order_acquire))
    {
        const size_t total = g_wf_active->jobs.size();
        if (total == 0) return 1.0;
        return (double)g_wf_active->done.load(std::memory_order_relaxed) / (double)total;
    }
    return g_wf_active->any_error.load() ? -1.0 : 1.0;
}

// 缓冲的首个错误串(工作流结束后有效); 无则 ""。
exp_str shader_compile_error()
{
    if (!g_wf_active || !g_wf_active->finished.load(std::memory_order_acquire))
        return_string("");
    return_string(g_wf_active->error);
}

// 当前工作流排队待编译的 shader 数量(含内部任务如 gpart; gpart 仅在确有陈旧时占 1)。
// 在 shader_compile_end 之后查询: 为 0 = 全部命中缓存无需编译(可用于隐藏进度条)。
exp_real shader_compile_count()
{
    if (!g_wf_active) return 0.0;
    return (double)g_wf_active->jobs.size();
}

// 向当前工作流注册一个内部编译任务(fn 在 worker 线程执行, 参数为工作流 cache_path)。
// 须在 shader_compile_begin 之后、shader_compile_end 之前调用; 否则返回 false。
bool shader_workflow_add_internal(std::function<void(const std::string&)> fn)
{
    if (!fn) return false;
    if (!g_wf_active || g_wf_active->started.load()) return false;
    ShaderJob job;
    job.internal = std::move(fn);
    g_wf_active->jobs.push_back(std::move(job));
    return true;
}

// 当前工作流的 cache_path(无活动工作流返回 ""), 供 gpart 主线程侧新鲜度检查用。
std::string shader_workflow_cache_path()
{
    return g_wf_active ? g_wf_active->cache_path : std::string();
}

// 阻塞直到当前工作流落定(无活动工作流则立即返回)。
// 防护: gpart_gpu_init 若在工作流未结束时被调用, 先等工作流收尾,
// 避免主线程与 worker 并发调用 D3DXCompileShader(无官方并发保证)。
void shader_workflow_wait_finished()
{
    CompileWorkflow* wf = g_wf_active;
    if (!wf || wf->finished.load(std::memory_order_acquire)) return;
    while (!wf->finished.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// ============================================================================
// 设备 Reset 前后总回调(注册见 init(); GMDirectX9 的 ResetDevice 在真 Reset
// 前后调用)
// ============================================================================

// pre(真 Reset 前): 丢弃打开中的图集批(设备已丢失, 提交必然失败; 引擎随后整帧
// 重画) + gpart 释放其 DEFAULT 池 RT 状态纹理(不释放会卡死 D3D9 Reset)。
// 全程不抛异常 —— 回调发生在引擎绘制序列中途的钩子里, 异常会炸穿引擎帧。
void gmgraphic_reset_pre()
{
    current_texture = atlas::texture_info{};   // 丢弃挂起批(等价 end_draw 的收尾赋值)
    gpart_reset_pre();
    surface_depth_reset_pre();
}

// SDF 内建着色器重建(源码是常量; 整设备重建后旧设备对象已消亡)。
static void rebuild_sdf_shaders()
{
    sdf_shader = -1;
    sdf_shader_premul = -1;
    sdf_shader_uniform = -1;
    sdf_shader_uniform_buffer = -1;
    sdf_shader_uniform_gamma = -1;

    if (d3d::version() == d3d::V9)
    {
        sdf_shader = (int)shader_create(ps_sdf_hlsl, "", "mainPS");
        sdf_shader_premul = (int)shader_create(ps_sdf_hlsl_premul, "", "mainPS");
        sdf_shader_uniform_buffer = (int)shader_get_uniform(sdf_shader, "u_buffer");
        sdf_shader_uniform_gamma = (int)shader_get_uniform(sdf_shader, "u_gamma");
    }
    else
    {
        sdf_shader = (int)shader_create_asm("", ps_sdf);
        sdf_shader_premul = (int)shader_create_asm("", ps_sdf_premul);
        sdf_shader_uniform = (int)shader_get_uniform(sdf_shader, "ps.0");
    }
    sdf::shader = sdf_shader;
}

// post(Reset/重建成功后): gpart 恢复 + recreated=true 时恢复本 DLL 其余设备资源。
// 用户 shader 的字节码创建后即弃, 无法重建 —— 全部销毁(句柄失效; SEH 兜底罕见
// 路径, 游戏需重新 shader_create)。SDF 内建着色器/顶点声明/白纹理/图集纹理均可重建。
void gmgraphic_reset_post(bool recreated)
{
    gpart_reset_post(recreated);
    surface_depth_reset_post(recreated);
    if (!recreated)
        return;   // 同设备 Reset: MANAGED 纹理/着色器/声明自动存活, 无事可做

    try
    {
        // 惰性资源: 置空待下次使用时重建
        if (s_white_tex) { d3d::release(s_white_tex); s_white_tex = nullptr; }
        d3d::invalidate_cached_device_objects();      // 共享声明 + 透传 VS
        vertex_on_device_recreated();                 // vertex_* 格式声明 + 冻结 VB 退化
        texture_atlas_on_device_recreated();          // 图集纹理(内存数据仍在者重传)

        // 用户 shader 无法重建 → 清表(先释放对象; sdf 内建的两个也在表里, 随后重建)
        for (auto& kv : shaders)
            bundle_release(kv.second);
        shaders.clear();
        uniforms.clear();
        current_shader = -1;
        vbuff_usevs = false;
        g_vs_needed = false;

        rebuild_sdf_shaders();
    }
    catch (...)
    {
        // 重建失败不让异常穿过钩子; 已处理的项保持已重建态, 其余留空待惰性重建
    }
}
