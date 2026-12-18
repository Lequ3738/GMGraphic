#include "../main.h"
#include "surface_depth.h"
#include <map>
#include <vector>
#include <cstring>

namespace
{
    struct Info
    {
        UINT width;
        UINT height;
        DWORD format;
        DWORD kind;
        BOOL readable;
        BOOL sampleable;
    };

    // ABI 镜像 GMDirectX9 source/surface_depth.h，只增不改。
    struct Api
    {
        DWORD size;
        DWORD version;
        bool (__cdecl* enable)(int);
        bool (__cdecl* disable)(int);
        bool (__cdecl* get_enabled)(int);
        bool (__cdecl* query)(int, Info*);
        bool (__cdecl* clear)(float);
        bool (__cdecl* read)(int, void*, UINT, const RECT*);
        void* (__cdecl* get_texture)(int);
        DWORD (__cdecl* generation)();
    };
    static_assert(sizeof(Api) == 40, "Gmdx9SurfaceDepthApiV1 ABI 镜像失配");

    const DWORD kFmtR32F = 114;     // D3DFMT_R32F
    const DWORD kFmtA8R8G8B8 = 21;  // D3DFMT_A8R8G8B8

    struct DepthTex
    {
        void* tex = nullptr;
        UINT width = 0;
        UINT height = 0;
        bool packed = false;
        DWORD generation = 0;
    };

    const Api* g_api = nullptr;
    std::map<int, DepthTex> g_cache;
    std::vector<float> g_read_buf;
    std::vector<unsigned char> g_pack_buf;

    const Api* sd_api()
    {
        if (g_api) return g_api;
        HMODULE h = GetModuleHandleA("GMDirectX9.dll");
        if (!h) return nullptr;
        typedef const Api* (__cdecl* GetApi)();
        GetApi get = (GetApi)GetProcAddress(h, "gmdx9_surface_depth_api");
        if (!get) return nullptr;
        const Api* api = get();
        if (api && api->size >= sizeof(Api) && api->version >= 1)
            g_api = api;
        return g_api;
    }

    void release_cache(int id)
    {
        std::map<int, DepthTex>::iterator it = g_cache.find(id);
        if (it == g_cache.end()) return;
        if (it->second.tex) d3d::release(it->second.tex);
        g_cache.erase(it);
    }

    void release_all()
    {
        for (std::map<int, DepthTex>::iterator it = g_cache.begin(); it != g_cache.end(); ++it)
            if (it->second.tex) d3d::release(it->second.tex);
        g_cache.clear();
        g_read_buf.clear();
        g_pack_buf.clear();
    }

    bool create_readback_tex(DepthTex& c, const Info& info, bool allow_r32f)
    {
        void* tex = nullptr;
        if (allow_r32f && SUCCEEDED(d3d::create_texture(info.width, info.height, 1, D3DUSAGE_DYNAMIC,
                kFmtR32F, D3DPOOL_DEFAULT, &tex)) && tex)
        {
            c.tex = tex;
            c.packed = false;
            return true;
        }
        tex = nullptr;
        if (SUCCEEDED(d3d::create_texture(info.width, info.height, 1, D3DUSAGE_DYNAMIC,
                kFmtA8R8G8B8, D3DPOOL_DEFAULT, &tex)) && tex)
        {
            c.tex = tex;
            c.packed = true;
            return true;
        }
        return false;
    }

    // 读回并上传到缓存纹理。硬件深度纹理路径无需读回。
    // 打包格式为 A8R8G8B8，深度 24 位放在 RGB，shader 解包：
    // (tex.r * 65536 + tex.g * 256 + tex.b) / 65793。
    bool update_texture(int id, const Info& info, const Api* api)
    {
        if (info.sampleable && api->get_texture(id))
        {
            release_cache(id);
            return true;
        }
        if (!info.readable) return false;

        DepthTex& c = g_cache[id];
        DWORD gen = api->generation();
        if (!c.tex || c.width != info.width || c.height != info.height || c.generation != gen)
        {
            if (c.tex) d3d::release(c.tex);
            c = DepthTex();
            c.width = info.width;
            c.height = info.height;
            c.generation = gen;
            if (!create_readback_tex(c, info, true))
            {
                g_cache.erase(id);
                return false;
            }
        }

        const size_t count = (size_t)info.width * info.height;
        g_read_buf.resize(count);
        if (!api->read(id, g_read_buf.data(), info.width * 4, nullptr)) return false;

        if (!c.packed)
        {
            if (SUCCEEDED(d3d::upload_texture_rect(c.tex, 0, 0, info.width, info.height,
                    kFmtR32F, g_read_buf.data(), info.width * 4)))
                return true;
            // R32F 上传失败时退回打包格式
            d3d::release(c.tex);
            c.tex = nullptr;
            if (!create_readback_tex(c, info, false) || !c.packed) return false;
        }

        g_pack_buf.resize(count * 4);
        DWORD* dst = (DWORD*)g_pack_buf.data();
        for (size_t i = 0; i < count; ++i)
        {
            float d = g_read_buf[i];
            if (d < 0.0f) d = 0.0f;
            else if (d > 1.0f) d = 1.0f;
            DWORD v = (DWORD)(d * 16777215.0f + 0.5f);
            if (v > 0xFFFFFFu) v = 0xFFFFFFu;
            dst[i] = 0xFF000000u | v;
        }
        return SUCCEEDED(d3d::upload_texture_rect(c.tex, 0, 0, info.width, info.height,
            kFmtA8R8G8B8, g_pack_buf.data(), info.width * 4));
    }
}

exp_real surface_set_depth_enabled(double surface_id, double enable)
{
    const Api* api = sd_api();
    if (!api || d3d::version() != d3d::V9) return gfalse;
    int id = (int)surface_id;
    bool ok = (enable > 0.0) ? api->enable(id) : api->disable(id);
    if (!ok) return gfalse;
    release_cache(id);
    return gtrue;
}

exp_real surface_get_depth_enabled(double surface_id)
{
    const Api* api = sd_api();
    if (!api || d3d::version() != d3d::V9) return gfalse;
    return api->get_enabled((int)surface_id) ? gtrue : gfalse;
}

exp_real surface_depth_clear(double z)
{
    const Api* api = sd_api();
    if (!api || d3d::version() != d3d::V9) return gfalse;
    return api->clear((float)z) ? gtrue : gfalse;
}

exp_real surface_depth_update(double surface_id)
{
    const Api* api = sd_api();
    if (!api || d3d::version() != d3d::V9) return gfalse;
    int id = (int)surface_id;
    Info info = {};
    if (!api->query(id, &info)) return gfalse;
    return update_texture(id, info, api) ? gtrue : gfalse;
}

exp_real surface_depth_bind(double stage, double surface_id)
{
    const Api* api = sd_api();
    if (!api || d3d::version() != d3d::V9) return gfalse;
    int id = (int)surface_id;
    Info info = {};
    if (!api->query(id, &info)) return gfalse;

    if (info.sampleable)
    {
        void* native = api->get_texture(id);
        if (!native) return gfalse;
        return SUCCEEDED(d3d::set_texture((DWORD)stage, native)) ? gtrue : gfalse;
    }
    if (!info.readable) return gfalse;

    std::map<int, DepthTex>::iterator it = g_cache.find(id);
    DWORD gen = api->generation();
    if (it == g_cache.end() || !it->second.tex || it->second.width != info.width ||
        it->second.height != info.height || it->second.generation != gen)
    {
        if (!update_texture(id, info, api)) return gfalse;
        it = g_cache.find(id);
    }
    if (it == g_cache.end() || !it->second.tex) return gfalse;
    return SUCCEEDED(d3d::set_texture((DWORD)stage, it->second.tex)) ? gtrue : gfalse;
}

void surface_depth_reset_pre()
{
    release_all();
}

void surface_depth_reset_post(bool recreated)
{
    (void)recreated;
}
