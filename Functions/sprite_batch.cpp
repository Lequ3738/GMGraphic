#include "sprite_batch.h"
#include "texture_atlas.h"
#include "draw_atlas.h"
#include "shader.h"
#include "math_s.h"

namespace
{
	// 原生 sprite 的帧纹理、渲染尺寸与原点，全部取自引擎存储（GM8.0 structNew）。
	bool native_sprite_frame(int spr, int subimg, void*& texture, int& width, int& height,
		int& tex_width, int& tex_height, double& origin_x, double& origin_y)
	{
		if (!gm::CGlobals::UseNewStructs())
			return false;

		gm::PGMSPRITESTORAGE storage = gm::CGMAPI::SpriteData();
		if (storage == nullptr || storage->sprites == nullptr || spr < 0 ||
			spr >= storage->arraySize)
			return false;

		gm::PGMSPRITE sprite = storage->sprites[spr];
		if (sprite == nullptr)
			return false;

		gm::GMSPRITE_NEW& info = sprite->structNew;
		if (info.subimageCount <= 0 || info.textureIds == nullptr)
			return false;

		int frame = subimg % info.subimageCount;
		if (frame < 0)
			frame += info.subimageCount;

		int texid = info.textureIds[frame];
		gm::GMTEXTURE* textures = gm::CGMAPI::GetTextureArray();
		if (textures == nullptr || texid < 0)
			return false;

		gm::GMTEXTURE& frame_tex = textures[texid];
		if (!frame_tex.isValid || frame_tex.texture == nullptr ||
			frame_tex.imageWidth <= 0 || frame_tex.imageHeight <= 0 ||
			frame_tex.textureWidth <= 0 || frame_tex.textureHeight <= 0)
			return false;

		texture = (void*)frame_tex.texture;
		width = frame_tex.imageWidth;
		height = frame_tex.imageHeight;
		tex_width = frame_tex.textureWidth;
		tex_height = frame_tex.textureHeight;
		origin_x = (double)info.originX;
		origin_y = (double)info.originY;
		return true;
	}

	void draw_native_sprite(void* texture, int width, int height, int tex_width, int tex_height,
		double origin_x, double origin_y, double x, double y, double xscale, double yscale,
		d3dcolor color)
	{
		// 与图集路径共用同一批：换纹理或缓冲余量不足时切段。
		if (current_texture.texture != texture || vbuff_c + 6 >= vb_count)
		{
			atlas::end_draw();
			atlas::start_draw(texture, D3DFMT_A8R8G8B8);
		}

		// -0.5 半像素偏移同图集路径；UV 按逻辑图尺寸占纹理尺寸的比例取。
		double left = -origin_x * xscale - 0.5;
		double top = -origin_y * yscale - 0.5;
		double right = (double)width * xscale + left;
		double bottom = (double)height * yscale + top;
		float u1 = (float)width / (float)tex_width;
		float v1 = (float)height / (float)tex_height;

		float x_lt = (float)(x + left);
		float y_lt = (float)(y + top);
		float x_rt = (float)(x + right);
		float y_rt = y_lt;
		float x_rb = x_rt;
		float y_rb = (float)(y + bottom);
		float x_lb = x_lt;
		float y_lb = y_rb;

		vertex::push_vertex_2d(x_lt, y_lt, 0.0f, 0.0f, color);
		vertex::push_vertex_2d(x_rt, y_rt, u1, 0.0f, color);
		vertex::push_vertex_2d(x_rb, y_rb, u1, v1, color);
		vertex::push_vertex_2d(x_lt, y_lt, 0.0f, 0.0f, color);
		vertex::push_vertex_2d(x_rb, y_rb, u1, v1, color);
		vertex::push_vertex_2d(x_lb, y_lb, 0.0f, v1, color);
	}
}

exp_real gmg_draw_sprite_ext(gm_real id, gm_real subimg, gm_real x, gm_real y,
	gm_real xscale, gm_real yscale, gm_real rot, gm_real color, gm_real alpha)
{
	try
	{
		if (rot != 0.0)
			return gfalse;

		d3dcolor col = col_d3d((int)color, alpha);

		if (id >= IMAGE_START_POSITION)
		{
			uint image_id = (uint)id;
			auto images_it = game_images.find(image_id);
			if (images_it == game_images.end() || images_it->second == nullptr ||
				images_it->second->frames.empty())
				return gfalse;

			texture_atlas::images& images = *images_it->second;
			if (images.frames[(uint)subimg % images.frames.size()].get() == nullptr)
				return gtrue;  // 空白帧无绘制，与图集路径一致

			auto atlas_it = game_texture_atlas.find(images.atlas_id);
			if (atlas_it == game_texture_atlas.end() || atlas_it->second == nullptr ||
				atlas_it->second->texture == nullptr)
				return gfalse;

			atlas::draw_sprite_ext(image_id, (uint)subimg, x, y, xscale, yscale, 0.0, col);
			return gtrue;
		}

		if (id < 0)
			return gfalse;

		void* texture = nullptr;
		int width = 0, height = 0, tex_width = 0, tex_height = 0;
		double origin_x = 0, origin_y = 0;
		if (!native_sprite_frame((int)id, (int)subimg, texture, width, height, tex_width,
			tex_height, origin_x, origin_y))
			return gfalse;

		draw_native_sprite(texture, width, height, tex_width, tex_height, origin_x, origin_y,
			x, y, xscale, yscale, col);
		return gtrue;
	}
	catch (...)
	{
		return gfalse;
	}
}
