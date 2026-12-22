#include "texture_atlas.h"
#include "lodepng.h"

std::unordered_map<uint, std::unique_ptr<texture_atlas>> game_texture_atlas;
std::unordered_map<uint, texture_atlas::images*> game_images;
std::unordered_map<uint, texture_atlas::images::sub_image*> game_textures;

uint texture_atlas_id_position = 1, 
	atlas_image_id = IMAGE_START_POSITION,
	atlas_texture_id = TEXTURE_START_POSITION;

enum class file_type { gmspr, png };

uint texture_atlas::texture_amplify_mask = 0;
std::vector<uint> texture_atlas::texture_amplify_mask_frames;

texture_atlas::texture_atlas(uint size, uint id)
{
	try
	{
		// 图集尺寸 4096/8192 按设备能力放开(现代 GPU 普遍 ≥8192);
		// 64~2048 恒可用(老硬件安全下限)。
		bool size_ok;
		switch (size)
		{
			case 64:
			case 128:
			case 256:
			case 512:
			case 1024:
			case 2048:
				size_ok = true;
				break;
			default:
				if (size == 4096 || size == 8192)
				{
					d3d::Caps caps;
					size_ok = d3d::get_caps(caps)
						&& size <= caps.max_tex_w && size <= caps.max_tex_h;
				}
				else
					size_ok = false;
				break;
		}
		if (size_ok)
		{
			texture_atlas::size = size;
			texture_atlas::id = id;
			data = std::vector<uchar>(size * size * 4, 0);
			bin = rbp::MaxRectsBinPack(size, size, true);
		}
		else
		{
			throw std::runtime_error("Invalid texture atlas size. "
				"Supported sizes are 64, 128, 256, 512, 1024, and 2048 "
				"(4096/8192 if the GPU supports them).");
		}

#ifdef _DEBUG
		OutputDebugStringA(("Texture atlas " + std::to_string(id) + " created with size " + 
			std::to_string(size) + ".\n").c_str());
#endif
	}
	transpond_catch("texture_atlas::texture_atlas(uint)")
}

texture_atlas::~texture_atlas()
{
	for (auto& images : images_list)
	{
		game_images.erase(images->image_id);

		for (auto& sub_image : images->frames)
		{
			if (sub_image != nullptr)
				game_textures.erase(sub_image->texture_id);
		}
		for (uint texture_id : images->frame_texture_ids)
			game_textures.erase(texture_id);
	}

	if (texture == nullptr)
		return;

	d3d::release(texture);
	texture = nullptr;

#ifdef _DEBUG
	OutputDebugStringA(("Texture atlas " + std::to_string(id) + " destroyed.\n").c_str());
#endif
}

void texture_atlas::add_image_to_memory(std::vector<uchar>& image_data,
	copy_image_rect& rect)
{
	try
	{
		// 边带样本源始终经 clamp 取到边缘行/列，掩码只决定每边写法：
		// 0 = 写边缘 RGB 并清 alpha，1 = 复制边缘整像素；角像素随相邻两边中较强的一档（扩张优先）。
		if (!rect.is_rotated)
		{
			// 上下各扩增1像素，以匹配 GameMaker 在边缘插值的特性
			for (int y = -1; y <= (int)rect.texture_height; ++y)
			{
				bool band_row = (y < 0 || y >= (int)rect.texture_height);
				uint src_y = (rect.bleed_y + (uint)std::clamp(y, 0, (int)rect.texture_height - 1));

				uchar* const dst_ptr = data.data() + ((rect.draw_y + (uint)y) * size + rect.draw_x) * 4;
				const uchar* const src_ptr = image_data.data() + (src_y * rect.image_width +
					rect.bleed_x) * 4;

				if (!band_row)
					std::memcpy(dst_ptr, src_ptr, rect.texture_width * 4);
				else
				{
					uint band_bit = (y < 0 ? ATLAS_BAND_TOP : ATLAS_BAND_BOTTOM);
					bool expand = (rect.amplify_mask & band_bit) != 0;

					for (uint x = 0; x < rect.texture_width; ++x)
					{
						uint32_t px = *(uint32_t*)(src_ptr + x * 4);
						((uint32_t*)dst_ptr)[x] = expand ? px : (px & 0x00FFFFFF);
					}
				}

				// 行首行尾的左右边带像素；在边带行上同时就是角像素，随上/下边共同判定
				uint band_bit_v = (y < 0 ? ATLAS_BAND_TOP : (y >= (int)rect.texture_height ?
					ATLAS_BAND_BOTTOM : 0));

				uint32_t left_px = *(uint32_t*)src_ptr;
				uint32_t right_px = *(uint32_t*)(src_ptr + (rect.texture_width - 1) * 4);

				((uint32_t*)dst_ptr)[-1] =
					((rect.amplify_mask & (ATLAS_BAND_LEFT | band_bit_v)) != 0) ?
					left_px : (left_px & 0x00FFFFFF);
				((uint32_t*)dst_ptr)[rect.texture_width] =
					((rect.amplify_mask & (ATLAS_BAND_RIGHT | band_bit_v)) != 0) ?
					right_px : (right_px & 0x00FFFFFF);
			}
		}
		else
		{
			uint dest_w = rect.texture_height;
			uint dest_h = rect.texture_width;

			// 旋转 90 度存储时图集方向与源图方向的边带对应关系：
			// 图集左/右带 ← 源图下/上边，图集上/下带 ← 源图左/右边
				for (int v = -1; v <= (int)dest_h; ++v)
				{
					for (int u = -1; u <= (int)dest_w; ++u)
					{
						uchar* const dst_pixel = data.data() + ((rect.draw_y + v) *
							size + rect.draw_x + u) * 4;

						const uint src_x = rect.bleed_x + (uint)std::clamp(v, 0, (int)dest_h - 1);
						const uint src_y = rect.bleed_y + (rect.texture_height - 1 -
							(uint)std::clamp(u, 0, (int)dest_w - 1));

						const uchar* src_pixel = image_data.data() + (src_y *
							rect.image_width + src_x) * 4;

						if (u >= 0 && u < (int)dest_w && v >= 0 && v < (int)dest_h)
						{
							*(uint32_t*)dst_pixel = *(uint32_t*)src_pixel;
							continue;
						}

						// 边带与角像素才按掩码取值；角像素命中两条带，扩张优先
						uint band_bits = 0;
						if (u < 0) band_bits |= ATLAS_BAND_BOTTOM;
						if (u >= (int)dest_w) band_bits |= ATLAS_BAND_TOP;
						if (v < 0) band_bits |= ATLAS_BAND_LEFT;
						if (v >= (int)dest_h) band_bits |= ATLAS_BAND_RIGHT;

						uint32_t px = *(uint32_t*)src_pixel;
						*(uint32_t*)dst_pixel = ((rect.amplify_mask & band_bits) != 0) ?
							px : (px & 0x00FFFFFF);
					}
				}
		}
	}
	transpond_catch("texture_atlas::add_image_to_memory(std::vector<uchar>&," 
		"copy_image_rect&)")
}

// 判断某帧是否为"真空帧"。cropped_rect 为 {0,0,0,0} 既可能是真空帧,
// 也可能是恰好占据 (0,0) 的 1x1 不透明图, 需扫描 alpha 通道确认。
static bool is_blank_frame(const gm::sprite& spr, uint i)
{
	if (spr.cropped_rects[i] != gm::image_rect{ 0, 0, 0, 0 })
		return false;

	if (i >= spr.data.size())
		return true;

	const std::vector<uchar>& img = spr.data[i];
	for (size_t k = 3; k < img.size(); k += 4)
	{
		if (img[k] != 0)
			return false;
	}
	return true;
}

int texture_atlas::add_image(gm::sprite& spr)
{
	try
	{
		if (read_only())
			throw std::runtime_error("Cannot add image to a burned atlas.");

		// 计算要绘制的子图的宽和高
		std::vector<rbp::RectSize> pack_rect_sizes(spr.frame_count());
		for (uint i = 0; i < spr.frame_count(); ++i)
		{
			// 每个子图增加 1 像素边距（共2像素），以避免采样时的边界问题
			// 宽 = 右 - 左 + 1；高 = 下 - 上 + 1
			pack_rect_sizes[i] = {
				spr.cropped_rects[i].right - spr.cropped_rects[i].left + 3,
				spr.cropped_rects[i].bottom - spr.cropped_rects[i].top + 3
			};
		}

		// 面积预检查
		uint needed_area = 0;
		for (uint i = 0; i < spr.frame_count(); ++i)
			needed_area += pack_rect_sizes[i].width * pack_rect_sizes[i].height;

		if (bin.Occupancy() + (double)needed_area / (size * size) > 1.0)
			return -1;

		// 进行打包计算
		rbp::MaxRectsBinPack backup = bin;  // 备份当前打包器状态
		std::vector<rbp::Rect> result(spr.frame_count());

		for (uint i = 0; i < spr.frame_count(); ++i)
		{
			if (is_blank_frame(spr, i))  // Is blank image
			{
				result[i] = { 0, 0, 0, 0 };
				continue;
			}

			rbp::Rect node = bin.Insert(pack_rect_sizes[i].width, 
				pack_rect_sizes[i].height,
				rbp::MaxRectsBinPack::RectBestShortSideFit);

			if (node.height == 0)  // 若任一子图打包失败，则整体打包失败
			{
				bin = std::move(backup);  // 恢复打包器状态
				return -1;
			}

			result[i] = node;
		}

		// 写入图集数据
		uint image_id = atlas_image_id++;
		images_ptr atlas_images = std::make_unique<images>(spr.width, spr.height,
			std::vector<images::sub_image_ptr>(spr.frame_count()), image_id, id);
		atlas_images->name = spr.name;
		atlas_images->frame_texture_ids.resize(spr.frame_count());

		for (uint i = 0; i < spr.frame_count(); ++i)
		{
			atlas_images->frame_texture_ids[i] = atlas_texture_id;

			bool is_blank = is_blank_frame(spr, i);
			if (is_blank)
			{
				atlas_images->frames[i] = nullptr;
				game_textures[atlas_texture_id] = nullptr;
				atlas_texture_id++;

				continue;
			}

			uint img_x = (uint)result[i].x + 1, img_y = (uint)result[i].y + 1;
			uint tx = (uint)pack_rect_sizes[i].width - 2;
			uint ty = (uint)pack_rect_sizes[i].height - 2;
			int orig_x = spr.xorig - spr.cropped_rects[i].left;
			int orig_y = spr.yorig - spr.cropped_rects[i].top;
			bool is_rotated = result[i].width != pack_rect_sizes[i].width;
			
			atlas_images->frames[i] = std::make_unique<images::sub_image>(
				img_x, img_y, tx, ty, orig_x, orig_y, is_rotated, atlas_texture_id, 
				image_id);

			game_textures[atlas_texture_id] = atlas_images->frames[i].get();
			atlas_texture_id++;

			// 逐帧 mask 列表比帧数短时，多出的帧回落 texture_amplify_mask
			uint mask = texture_amplify_mask;
			if (i < texture_amplify_mask_frames.size())
				mask = texture_amplify_mask_frames[i];

			copy_image_rect rect = {
				.draw_x = img_x, .draw_y = img_y,
				.texture_width = tx, .texture_height = ty,

				.bleed_x = (uint)spr.cropped_rects[i].left,
				.bleed_y = (uint)spr.cropped_rects[i].top,
				.image_width = spr.width, .image_height = spr.height,

				.is_rotated = is_rotated,
				.amplify_mask = mask
			};

			add_image_to_memory(spr.data[i], rect);
		}

		game_images[image_id] = atlas_images.get();
		images_list.push_back(std::move(atlas_images));

		return (int)image_id;
	}
	transpond_catch("texture_atlas::add_image(gm::sprite&)")
}

gm::sprite texture_atlas::decode_image(const std::string& image_file)
{
	try
	{
		// 解析图像文件
		file_type kind = file_type::gmspr;
		gm::sprite spr;

		gm_string ext = gm::filename_ext(image_file);
		if (strcmp(ext, ".png") == 0)
			kind = file_type::png;
		else if (strcmp(ext, ".gmspr") == 0)
			kind = file_type::gmspr;
		else
		{
			throw std::runtime_error("Unsupported file type for adding to texture atlas: " +
				std::string(ext));
		}

		if (kind == file_type::gmspr)
			spr = gm::decode_gmspr(image_file);
		else
			spr = gm::decode_png(image_file);

		return spr;
	}
	transpond_catch("texture_atlas::decode_image(std::string&)")
}

gm::sprite texture_atlas::decode_sprite(uint id)
{
	try
	{
		return gm::get_sprite_data(id);
	}
	transpond_catch("texture_atlas::decode_sprite(uint)");
}

gm::sprite texture_atlas::decode_background(uint id)
{
	try
	{
		return gm::get_background_data(id);
	}
	transpond_catch("texture_atlas::decode_background(uint)");
}

bool texture_atlas::burn(bool del_memdata)
{
	try
	{
		if (read_only())
			return false;

		if (texture == nullptr)
		{
			D3DCheck(d3d::create_texture(size, size, 1, 0, D3DFMT_A8R8G8B8,
				D3DPOOL_MANAGED, &texture), 0);
		}
		D3DCheck(d3d::upload_texture(texture, size, size, D3DFMT_A8R8G8B8,
			data.data(), size * 4), 1);

		if (del_memdata)
			data.clear();

		return true;
	}
	transpond_catch("texture_atlas::burn(bool)")
}

template <typename T>
static void file_write(std::ofstream& ofs, T value)
{
	if constexpr (std::is_same_v<T, std::string>)
	{
		file_write(ofs, (uint)value.size());
		ofs.write(value.data(), std::streamsize(value.size()));
	}
	else
		ofs.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

template <typename T>
static void file_read(std::ifstream& ifs, T& value)
{
	if constexpr (std::is_same_v<T, std::string>)
	{
		uint size = 0;
		file_read(ifs, size);
		value.resize(size);
		ifs.read(value.data(), std::streamsize(size));
	}
	else
		ifs.read(reinterpret_cast<char*>(&value), sizeof(T));
}

void texture_atlas::save(path& file_path) const
{
	try
	{
		if (texture == nullptr)
		{
			throw std::runtime_error("This texture set has not been uploaded to the GPU end.\r\n"
				"Path: " + file_path.string());
		}

		// 保存纹理图集图像文件。
		// 内存 data 还在时优先用它编码(避免从 GPU 读回可能过期的纹理),
		// 否则从 GPU 读回。
		std::vector<uchar> image;
		uint w = size, h = size;

		if (!data.empty())
		{
			image.resize(data.size());
			for (size_t i = 0; i < data.size(); i += 4)
			{
				image[i] = data[i + 2];     // B -> R
				image[i + 1] = data[i + 1]; // G
				image[i + 2] = data[i];     // R -> B
				image[i + 3] = data[i + 3]; // A
			}
		}
		else
		{
			auto [d3dimage, rw, rh] = gm::get_image_data(texture);
			w = rw;
			h = rh;
			image.resize(d3dimage.size());
			for (size_t i = 0; i < d3dimage.size(); i += 4)
			{
				image[i] = d3dimage[i + 2];     // B -> R
				image[i + 1] = d3dimage[i + 1]; // G
				image[i + 2] = d3dimage[i];     // R -> B
				image[i + 3] = d3dimage[i + 3]; // A
			}
		}

		lodepng::encode(file_path.string() + ".png", image.data(), w, h);

		// 保存纹理图集位置信息文件
		std::ofstream ofs(file_path.string() + ".bin", std::ios::binary | std::ios::trunc);
		if (!ofs)
			throw std::runtime_error("Fail to open the file " + file_path.string() + ".bin.");

		ofs.exceptions(std::ios::badbit | std::ios::failbit);

		file_write(ofs, size);
		file_write(ofs, (uint)images_list.size());

		for (auto& pimages : images_list)
		{
			texture_atlas::images& images = *pimages;

			file_write(ofs, images.name);

			file_write(ofs, images.image_width);
			file_write(ofs, images.image_height);

			file_write(ofs, (uint)images.frames.size());

			for (auto& psub_image : images.frames)
			{
				if (psub_image == nullptr)
				{
					file_write(ofs, 0U);
					file_write(ofs, 0U);
					file_write(ofs, 0U);
					file_write(ofs, 0U);

					file_write(ofs, 0);
					file_write(ofs, 0);

					file_write(ofs, false);
				}
				else
				{
					auto& sub_image = *psub_image;

					file_write(ofs, sub_image.texture_left);
					file_write(ofs, sub_image.texture_top);
					file_write(ofs, sub_image.texture_width);
					file_write(ofs, sub_image.texture_height);

					file_write(ofs, sub_image.orig_x);
					file_write(ofs, sub_image.orig_y);

					file_write(ofs, sub_image.is_rotated);
				}
			}
		}
	}
	transpond_catch("texture_atlas::save(path&)")
}

std::vector<texture_atlas::images*> texture_atlas::load(path& file_path)
{
	try
	{
		std::vector<images*> result;

		// 加载纹理图集位置信息文件
		std::ifstream ifs(file_path.string() + ".bin", std::ios::binary);
		if (!ifs)
			throw std::runtime_error("Fail to open the file " + file_path.string() + ".bin.");

		ifs.exceptions(std::ios::badbit | std::ios::failbit);

		file_read(ifs, size);

		uint images_list_size;
		file_read(ifs, images_list_size);
		images_list.resize(images_list_size);

		for (uint i = 0; i < images_list_size; ++i)
		{
			uint image_width, image_height, frames_size;
			std::string name;

			file_read(ifs, name);

			file_read(ifs, image_width);
			file_read(ifs, image_height);

			file_read(ifs, frames_size);

			uint image_id = atlas_image_id++;
			images_list[i] = std::make_unique<images>(image_width, image_height,
				std::vector<images::sub_image_ptr>(frames_size), image_id, id);
			images_list[i]->name = name;
			images_list[i]->frame_texture_ids.resize(frames_size);

			game_images[image_id] = images_list[i].get();
			result.push_back(images_list[i].get());

			images_list[i]->frames.resize(frames_size);

			for (uint j = 0; j < frames_size; ++j)
			{
				images_list[i]->frame_texture_ids[j] = atlas_texture_id;

				uint texture_left, texture_top, texture_width, texture_height;
				int orig_x, orig_y;
				bool is_rotated;

				file_read(ifs, texture_left);
				file_read(ifs, texture_top);
				file_read(ifs, texture_width);
				file_read(ifs, texture_height);

				file_read(ifs, orig_x);
				file_read(ifs, orig_y);

				file_read(ifs, is_rotated);

				bool is_blank = (texture_left == 0U && texture_top == 0U && texture_width == 0U
					&& texture_height == 0U && orig_x == 0 && orig_y == 0 && !is_rotated);

				if (!is_blank)
				{
					images_list[i]->frames[j] = std::make_unique<images::sub_image>(
						texture_left, texture_top, texture_width, texture_height,
						orig_x, orig_y, is_rotated, atlas_texture_id, image_id);

					game_textures[atlas_texture_id] = images_list[i]->frames[j].get();
				}
				else
				{
					images_list[i]->frames[j] = nullptr;
					game_textures[atlas_texture_id] = nullptr;
				}

				atlas_texture_id++;
			}
		}

		// 加载纹理图集图像文件
		std::vector<uchar> image, d3dimage;
		uint width, height;
		uint error = lodepng::decode(image, width, height, file_path.string() + ".png");
		if (error)
			throw std::runtime_error(lodepng_error_text(error));

		// 将 RGBA 格式的数据转换为 D3D8 所需的 ARGB 格式
		d3dimage.resize(image.size());
		for (size_t i = 0; i < image.size(); i += 4)
		{
			d3dimage[i] = image[i + 2];     // R -> B
			d3dimage[i + 1] = image[i + 1]; // G
			d3dimage[i + 2] = image[i];     // B -> R
			d3dimage[i + 3] = image[i + 3]; // A
		}

		if (read_only())
			throw std::runtime_error("The atlas is read only.");

		// 首次加载时创建 GPU 纹理, 之后只做像素上传。
		if (texture == nullptr)
		{
			D3DCheck(d3d::create_texture(width, height, 1, 0, D3DFMT_A8R8G8B8,
				D3DPOOL_MANAGED, &texture), 0);
		}
		D3DCheck(d3d::upload_texture(texture, width, height, D3DFMT_A8R8G8B8,
			d3dimage.data(), width * 4), 1);

		// 缓存加载后即只读，禁止继续 add_image/burn；整设备重建靠 source_path 重传
		data.clear();
		source_path = file_path.string();

		return result;
	}
	transpond_catch("texture_atlas::load(path&)")
}

// ============================================================================
// 整设备重建后的恢复(GMDirectX9 reset 回调 recreated 路径)。
// 图集纹理为 MANAGED 池: 普通设备 Reset 自动存活; 整设备重建时随旧设备消亡。
// 内存数据仍在(data 未清)的图集重新创建+上传; 只读缓存图集从 source_path 重新
// 解码 .png 重建纹理, 不重建 images/metadata; 无数据无路径则纹理置空。
// ============================================================================
static bool upload_atlas_png(texture_atlas& atlas, const std::string& png_path)
{
	std::vector<uchar> image, d3dimage;
	uint width = 0, height = 0;
	uint error = lodepng::decode(image, width, height, png_path);
	if (error)
		return false;

	d3dimage.resize(image.size());
	for (size_t i = 0; i + 3 < image.size(); i += 4)
	{
		d3dimage[i] = image[i + 2];
		d3dimage[i + 1] = image[i + 1];
		d3dimage[i + 2] = image[i];
		d3dimage[i + 3] = image[i + 3];
	}

	void* texture = nullptr;
	if (FAILED(d3d::create_texture(width, height, 1, 0, D3DFMT_A8R8G8B8,
		D3DPOOL_MANAGED, &texture)))
		return false;
	if (FAILED(d3d::upload_texture(texture, width, height, D3DFMT_A8R8G8B8,
		d3dimage.data(), width * 4)))
	{
		d3d::release(texture);
		return false;
	}

	atlas.texture = texture;
	return true;
}

void texture_atlas_on_device_recreated()
{
    for (auto& kv : game_texture_atlas)
    {
        texture_atlas& atlas = *kv.second;
        if (atlas.texture == nullptr) continue;
        d3d::release(atlas.texture);
        atlas.texture = nullptr;
        if (!atlas.data.empty())
            atlas.burn(false);   // 重建纹理并重传(不删内存数据)
        else if (!atlas.source_path.empty())
            upload_atlas_png(atlas, atlas.source_path + ".png");
    }
}

// 子图逻辑 UV [0,1] 到图集 UV 的仿射变换系数 [m00,m01,m10,m11,tx,ty]。
// 非旋转: u'=(left+u*w)/size, v'=(top+v*h)/size;
// 旋转: 逻辑 TL→(left+h,top), TR→(left+h,top+w), BR→(left,top+w), BL→(left,top)，均除以 size。
void atlas_sub_image_uv_transform(const texture_atlas::images::sub_image& sub,
	uint atlas_size, float out[6])
{
	const float s = atlas_size ? (float)atlas_size : 1.0f;
	const float l = (float)sub.texture_left;
	const float t = (float)sub.texture_top;
	const float w = (float)sub.texture_width;
	const float h = (float)sub.texture_height;

	if (!sub.is_rotated)
	{
		out[0] = w / s; out[1] = 0.0f;
		out[2] = 0.0f;  out[3] = h / s;
		out[4] = l / s; out[5] = t / s;
	}
	else
	{
		out[0] = 0.0f;  out[1] = -h / s;
		out[2] = w / s; out[3] = 0.0f;
		out[4] = (l + h) / s; out[5] = t / s;
	}
}

void atlas_sub_image_uv_corners(const texture_atlas::images::sub_image& sub,
	uint atlas_size, float out[8])
{
	float m[6];
	atlas_sub_image_uv_transform(sub, atlas_size, m);

	// 顺序 TL, TR, BR, BL
	out[0] = m[4];
	out[1] = m[5];
	out[2] = m[0] + m[4];
	out[3] = m[2] + m[5];
	out[4] = m[0] + m[1] + m[4];
	out[5] = m[2] + m[3] + m[5];
	out[6] = m[1] + m[4];
	out[7] = m[3] + m[5];
}

static bool is_native_texture_id(gm_real texid)
{
	return texid >= 0.0 && texid < (gm_real)TEXTURE_START_POSITION;
}

struct virtual_texture_ref
{
	texture_atlas* atlas = nullptr;
	texture_atlas::images* image = nullptr;
	texture_atlas::images::sub_image* sub = nullptr;
	uint frame = 0;
	bool blank = false;
};

// 解析虚拟纹理 ID；game_textures 命中即有效，空白帧没有子图元数据。
static bool resolve_virtual_texture(uint id, virtual_texture_ref& out)
{
	auto it = game_textures.find(id);
	if (it == game_textures.end())
		return false;

	if (it->second == nullptr)
	{
		out.blank = true;
		return true;
	}

	texture_atlas::images::sub_image* sub = it->second;
	out.sub = sub;

	auto img_it = game_images.find(sub->image_id);
	if (img_it == game_images.end() || img_it->second == nullptr)
		return false;
	out.image = img_it->second;

	auto atlas_it = game_texture_atlas.find(out.image->atlas_id);
	if (atlas_it == game_texture_atlas.end() || atlas_it->second == nullptr)
		return false;
	out.atlas = atlas_it->second.get();

	for (uint i = 0; i < out.image->frames.size(); ++i)
	{
		if (out.image->frames[i].get() == sub)
		{
			out.frame = i;
			break;
		}
	}
	return true;
}

// ==================== Export Functions ====================

#pragma region Texture Atlas Create / Add image

exp_real texture_atlas_create(gm_real size)
{
	try
	{
		uint id = texture_atlas_id_position++;

		game_texture_atlas[id] = std::make_unique<texture_atlas>((uint)size, id);
		return (gm_real)id;
	}
	simple_catch("texture_atlas_create", -1)
}

exp_real texture_atlas_delete(gm_real id)
{
	try
	{
		game_texture_atlas.erase((uint)id);
		return gtrue;
	}
	simple_catch("texture_atlas_delete", gfalse)
}

exp_real texture_atlas_add_file(gm_real id, gm_string file)
{
	try
	{
		texture_atlas& atlas = *game_texture_atlas.at((uint)id);
		std::string f(file);
		gm::sprite sprite = atlas.decode_image(f);
		return (gm_real)atlas.add_image(sprite);
	}
	simple_catch("texture_atlas_add_file", -1)
}

exp_real texture_atlas_add_sprite(gm_real id, gm_real spr)
{
	try
	{
		texture_atlas& atlas = *game_texture_atlas.at((uint)id);
		gm::sprite sprite = atlas.decode_sprite((uint)spr);
		return (gm_real)atlas.add_image(sprite);
	}
	simple_catch("texture_atlas_add_sprite", -1)
}

exp_real texture_atlas_add_background(gm_real id, gm_real back)
{
	try
	{
		texture_atlas& atlas = *game_texture_atlas.at((uint)id);
		gm::sprite sprite = atlas.decode_background((uint)back);
		return (gm_real)atlas.add_image(sprite);
	}
	simple_catch("texture_atlas_add_sprite", -1)
}

exp_real texture_atlas_burn(gm_real id, gm_real del_memdata)
{
	try
	{
		texture_atlas& atlas = *game_texture_atlas.at((uint)id);
		return (gm_real)atlas.burn((bool)del_memdata);
	}
	simple_catch("texture_atlas_burn", gfalse)
}

exp_real texture_atlas_save(gm_real id, gm_string file_path)
{
	try
	{
		texture_atlas& atlas = *game_texture_atlas.at((uint)id);
		path p(file_path);
		atlas.save(p);
		return gtrue;
	}
	simple_catch("texture_atlas_save", gfalse)
}

exp_real texture_atlas_load(gm_string file_path)
{
	try
	{
		// 先从 .bin 头读取图集边长, 创建对应大小的图集, 避免默认 1024 浪费
		uint size = 1024;
		{
			std::ifstream ifs(std::string(file_path) + ".bin", std::ios::binary);
			if (!ifs)
				throw std::runtime_error("Fail to open the file " + std::string(file_path) + ".bin.");
			ifs.read(reinterpret_cast<char*>(&size), sizeof(size));
		}

		uint id = texture_atlas_id_position++;
		path p(file_path);

		game_texture_atlas[id] = std::make_unique<texture_atlas>(size, id);
		auto images = game_texture_atlas[id]->load(p);

		int result = gm::ds_map_create();
		gm::ds_map_add(result, "/Result/", (gm_real)id);
		for (auto& i : images)
			gm::ds_map_add(result, i->name, (gm_real)i->image_id);

		return (gm_real)result;
	}
	simple_catch("texture_atlas_load", -1)
}

static std::unordered_map<uint, texture_atlas*> update_atlas_map;
static bool use_update_atlas = false;

exp_real texture_atlas_auto_start()
{
	use_update_atlas = true;
	return gtrue;
}

#define ADD_EXISTING_ATLAS													\
{																			\
	if (atlas->read_only())													\
		continue;															\
																			\
	int image_id = atlas->add_image(sprite);								\
	if (image_id != -1)														\
		return (gm_real)image_id;											\
}

#define ADD_ATLAS															\
	if (!use_update_atlas)													\
	{																		\
		for (auto& [atlas_id, atlas] : game_texture_atlas)					\
			ADD_EXISTING_ATLAS												\
	}																		\
	else																	\
	{																		\
		for (auto& [atlas_id, atlas] : update_atlas_map)					\
			ADD_EXISTING_ATLAS												\
	}

#define ADD_NEW_ATLAS														\
	uint id = texture_atlas_id_position++;									\
																			\
	game_texture_atlas[id] = std::make_unique<texture_atlas>(1024, id);		\
	texture_atlas& atlas = *game_texture_atlas[id];							\
																			\
	if (use_update_atlas)													\
		update_atlas_map[id] = &atlas;										\
																			\
	return static_cast<gm_real>(atlas.add_image(sprite));

exp_real texture_atlas_auto_add_file(gm_string file)
{
	try
	{
		std::string f(file);
		gm::sprite sprite = texture_atlas::decode_image(f);

		ADD_ATLAS;
		ADD_NEW_ATLAS;
	}
	simple_catch("texture_atlas_auto_add_file", -1)
}

exp_real texture_atlas_auto_add_sprite(gm_real spr)
{
	try
	{
		gm::sprite sprite = texture_atlas::decode_sprite((uint)spr);

		ADD_ATLAS;
		ADD_NEW_ATLAS;
	}
	simple_catch("texture_atlas_auto_add_sprite", -1)
}

exp_real texture_atlas_auto_add_background(gm_real back)
{
	try
	{
		gm::sprite sprite = texture_atlas::decode_background((uint)back);

		ADD_ATLAS;
		ADD_NEW_ATLAS;
	}
	simple_catch("texture_atlas_auto_add_sprite", -1)
}

exp_real texture_atlas_auto_finish(gm_real dont_twice)
{
	try
	{
		if (!use_update_atlas)
		{
			for (auto& [atlas_id, atlas] : game_texture_atlas)
			{
				if ((atlas->texture == nullptr && dont_twice) || !dont_twice)
					atlas->burn();
			}

			return -2;
		}
		else
		{
			int result = -2;
			if (!update_atlas_map.empty())
				result = gm::ds_list_create();

			for (auto& [atlas_id, atlas] : update_atlas_map)
			{
				if ((atlas->texture == nullptr && dont_twice) || !dont_twice)
					atlas->burn();

				gm::ds_list_add(result, (int)atlas_id);
			}

			update_atlas_map.clear();
			use_update_atlas = false;

			return result;
		}
	}
	simple_catch("texture_atlas_auto_finish", -1)
}

#undef ADD_NEW_ATLAS
#undef ADD_ATLAS
#undef ADD_EXISTING_ATLAS

#pragma endregion

#pragma region Get

exp_real texture_atlas_count()
{
	return (gm_real)game_texture_atlas.size();
}

exp_real texture_atlas_exists(gm_real id)
{
	return game_texture_atlas.count((uint)id) ? gtrue : gfalse;
}

exp_real texture_atlas_find_first()
{
	return game_texture_atlas.empty() ? -1 : 
		(gm_real)game_texture_atlas.begin()->first;
}

exp_real texture_atlas_find_next(gm_real id)
{
	auto it = game_texture_atlas.find((uint)id);
	if (it == game_texture_atlas.end() || std::next(it) == game_texture_atlas.end())
		return -1;
	return (gm_real)std::next(it)->first;
}

exp_real texture_atlas_find_last()
{
	return game_texture_atlas.empty() ? -1 : 
		(gm_real)std::prev(game_texture_atlas.end())->first;
}

exp_real texture_atlas_get_image_count(gm_real atlas_id)
{
	try
	{
		texture_atlas* atlas = game_texture_atlas.at((uint)atlas_id).get();
		return (gm_real)atlas->images_list.size();
	}
	simple_catch("texture_atlas_get_image_count", -1)
}

exp_real image_get_texture_atlas(gm_real image_id)
{
	try
	{
		texture_atlas::images* image = game_images.at((uint)image_id);
		return (gm_real)image->atlas_id;
	}
	simple_catch("image_get_texture_atlas", -1)
}

exp_real texture_atlas_get_image(gm_real atlas_id, gm_real pos)
{
	try
	{
		texture_atlas* atlas = game_texture_atlas.at((uint)atlas_id).get();
		return (gm_real)atlas->images_list.at((uint)pos)->image_id;
	}
	simple_catch("image_get_texture_atlas", -1)
}

exp_real texture_get_image(gm_real texture_id)
{
	try
	{
		texture_atlas::images::sub_image* sub_image = game_textures.at((uint)texture_id);
		return (gm_real)sub_image->image_id;
	}
	simple_catch("texture_get_sub_image", -1)
}

exp_real atlas_sprite_get_texture(gm_real spr, gm_real subimg)
{
	try
	{
		if ((uint)spr < IMAGE_START_POSITION)
			return gm::sprite_get_texture((int)spr, (int)subimg);

		texture_atlas::images* image = game_images.at((uint)spr);
		if ((uint)subimg >= image->frames.size())
			return -1;
		texture_atlas::images::sub_image* sub_image = image->frames.at((uint)subimg).get();
		if (sub_image == nullptr)  // 空白帧
			return -1;
		return sub_image->texture_id;
	}
	simple_catch("sprite_get_texture", -1)
}

exp_real atlas_background_get_texture(gm_real back)
{
	try
	{
		if ((uint)back < IMAGE_START_POSITION)
			return gm::background_get_texture((int)back);

		texture_atlas::images* image = game_images.at((uint)back);
		if (image->frames.empty())
			return -1;
		texture_atlas::images::sub_image* sub_image = image->frames.at(0).get();
		if (sub_image == nullptr)  // 空白帧
			return -1;
		return sub_image->texture_id;
	}
	simple_catch("sprite_get_texture", -1)
}

exp_real atlas_sprite_get_width(gm_real id)
{
	try
	{
		if ((uint)id < IMAGE_START_POSITION)
			return gm::sprite_get_width((int)id);

		texture_atlas::images* image = game_images.at((uint)id);
		return (gm_real)image->image_width;
	}
	simple_catch("atlas_sprite_get_width", 0)
}

exp_real atlas_sprite_get_height(gm_real id)
{
	try
	{
		if ((uint)id < IMAGE_START_POSITION)
			return gm::sprite_get_height((int)id);

		texture_atlas::images* image = game_images.at((uint)id);
		return (gm_real)image->image_height;
	}
	simple_catch("atlas_sprite_get_height", 0)
}

exp_real atlas_background_get_width(gm_real id)
{
	try
	{
		if ((uint)id < IMAGE_START_POSITION)
			return gm::background_get_width((int)id);

		texture_atlas::images* image = game_images.at((uint)id);
		return (gm_real)image->image_width;
	}
	simple_catch("atlas_sprite_get_width", 0)
}

exp_real atlas_background_get_height(gm_real id)
{
	try
	{
		if ((uint)id < IMAGE_START_POSITION)
			return gm::background_get_height((int)id);

		texture_atlas::images* image = game_images.at((uint)id);
		return (gm_real)image->image_height;
	}
	simple_catch("atlas_sprite_get_height", 0)
}

exp_real atlas_texture_get_width(gm_real id)
{
	try
	{
		if ((uint)id < TEXTURE_START_POSITION)
			return gm::texture_get_width((int)id);

		texture_atlas::images::sub_image* subimg = game_textures.at((uint)id);
		if (subimg == nullptr)  // 空白帧
			return 0;
		return (gm_real)subimg->texture_width;
	}
	simple_catch("atlas_texture_get_width", 0)
}

exp_real atlas_texture_get_height(gm_real id)
{
	try
	{
		if ((uint)id < TEXTURE_START_POSITION)
			return gm::texture_get_height((int)id);

		texture_atlas::images::sub_image* subimg = game_textures.at((uint)id);
		if (subimg == nullptr)  // 空白帧
			return 0;
		return (gm_real)subimg->texture_height;
	}
	simple_catch("atlas_texture_get_width", 0)
}

exp_real texture_get_atlas_x(gm_real id)
{
	try
	{
		if ((uint)id < TEXTURE_START_POSITION)
			return 0;

		texture_atlas::images::sub_image* subimg = game_textures.at((uint)id);
		if (subimg == nullptr)  // 空白帧
			return 0;
		return (gm_real)subimg->texture_left;
	}
	simple_catch("texture_get_atlas_x", -1)
}

exp_real texture_get_atlas_y(gm_real id)
{
	try
	{
		if ((uint)id < TEXTURE_START_POSITION)
			return 0;

		texture_atlas::images::sub_image* subimg = game_textures.at((uint)id);
		if (subimg == nullptr)  // 空白帧
			return 0;
		return (gm_real)subimg->texture_top;
	}
	simple_catch("texture_get_atlas_y", -1)
}

exp_real texture_atlas_get_size(gm_real atlas_id)
{
	try
	{
		if (atlas_id < 0)
			return -1;
		auto it = game_texture_atlas.find((uint)atlas_id);
		if (it == game_texture_atlas.end() || it->second == nullptr)
			return -1;
		return (gm_real)it->second->size;
	}
	simple_catch("texture_atlas_get_size", -1)
}

exp_real texture_get_atlas_size(gm_real texid)
{
	try
	{
		if (texid < 0 || is_native_texture_id(texid))
			return -1;

		virtual_texture_ref ref;
		if (!resolve_virtual_texture((uint)texid, ref))
			return -1;
		if (ref.atlas == nullptr)
			return 0;
		return (gm_real)ref.atlas->size;
	}
	simple_catch("texture_get_atlas_size", -1)
}

exp_real texture_get_frame(gm_real texid)
{
	try
	{
		if (texid < 0 || is_native_texture_id(texid))
			return -1;

		virtual_texture_ref ref;
		if (!resolve_virtual_texture((uint)texid, ref))
			return -1;
		return (gm_real)ref.frame;
	}
	simple_catch("texture_get_frame", -1)
}

exp_real atlas_texture_is_rotated(gm_real texid)
{
	try
	{
		if (texid < 0)
			return -1;
		if (is_native_texture_id(texid))
			return 0;

		virtual_texture_ref ref;
		if (!resolve_virtual_texture((uint)texid, ref))
			return -1;
		if (ref.blank || ref.sub == nullptr)
			return 0;
		return ref.sub->is_rotated ? 1 : 0;
	}
	simple_catch("atlas_texture_is_rotated", -1)
}

exp_real atlas_texture_is_blank(gm_real texid)
{
	try
	{
		if (texid < 0)
			return -1;
		if (is_native_texture_id(texid))
			return 0;

		auto it = game_textures.find((uint)texid);
		if (it == game_textures.end())
			return -1;
		return it->second == nullptr ? 1 : 0;
	}
	simple_catch("atlas_texture_is_blank", -1)
}

exp_real atlas_texture_get_xoffset(gm_real texid)
{
	try
	{
		if (texid < 0)
			return -1;
		if (is_native_texture_id(texid))
			return 0;

		virtual_texture_ref ref;
		if (!resolve_virtual_texture((uint)texid, ref))
			return -1;
		if (ref.blank || ref.sub == nullptr)
			return 0;
		return (gm_real)ref.sub->orig_x;
	}
	simple_catch("atlas_texture_get_xoffset", -1)
}

exp_real atlas_texture_get_yoffset(gm_real texid)
{
	try
	{
		if (texid < 0)
			return -1;
		if (is_native_texture_id(texid))
			return 0;

		virtual_texture_ref ref;
		if (!resolve_virtual_texture((uint)texid, ref))
			return -1;
		if (ref.blank || ref.sub == nullptr)
			return 0;
		return (gm_real)ref.sub->orig_y;
	}
	simple_catch("atlas_texture_get_yoffset", -1)
}

exp_real atlas_texture_get_info(gm_real texid)
{
	try
	{
		if (texid < 0)
			return -1;

		bool native = is_native_texture_id(texid);
		virtual_texture_ref ref;

		if (!native && !resolve_virtual_texture((uint)texid, ref))
			return -1;

		int map = gm::ds_map_create();
		auto put = [&](const char* key, double value) {
			gm::ds_map_add(map, key, (gm_real)value);
		};

		if (native)
		{
			int tid = (int)texid;
			bool exists = gmapi->GetDirect3DTexture(tid) != nullptr;
			double w = 0, h = 0;
			if (exists)
			{
				try { w = (double)gm::texture_get_width(tid); } catch (...) {}
				try { h = gm::texture_get_height(tid); } catch (...) {}
			}

			put("valid", exists ? 1 : 0);
			put("kind", 0);
			put("texture_id", tid);
			put("image_id", 0);
			put("atlas_id", 0);
			put("frame", 0);
			put("atlas_size", 0);
			put("rect_x", 0);
			put("rect_y", 0);
			put("rect_w", 0);
			put("rect_h", 0);
			put("logical_w", w);
			put("logical_h", h);
			put("rotated", 0);
			put("orig_x", 0);
			put("orig_y", 0);
			put("blank", 0);
			put("u0", 0); put("v0", 0);
			put("u1", 1); put("v1", 0);
			put("u2", 1); put("v2", 1);
			put("u3", 0); put("v3", 1);
			return (gm_real)map;
		}

		if (ref.blank || ref.sub == nullptr)
		{
			put("valid", 1);
			put("kind", 2);
			put("texture_id", texid);
			put("image_id", 0);
			put("atlas_id", 0);
			put("frame", 0);
			put("atlas_size", 0);
			put("rect_x", 0);
			put("rect_y", 0);
			put("rect_w", 0);
			put("rect_h", 0);
			put("logical_w", 0);
			put("logical_h", 0);
			put("rotated", 0);
			put("orig_x", 0);
			put("orig_y", 0);
			put("blank", 1);
			put("u0", 0); put("v0", 0);
			put("u1", 0); put("v1", 0);
			put("u2", 0); put("v2", 0);
			put("u3", 0); put("v3", 0);
			return (gm_real)map;
		}

		const texture_atlas::images::sub_image& sub = *ref.sub;
		float uv[8];
		atlas_sub_image_uv_corners(sub, ref.atlas->size, uv);

		put("valid", 1);
		put("kind", 1);
		put("texture_id", texid);
		put("image_id", (double)ref.image->image_id);
		put("atlas_id", (double)ref.atlas->id);
		put("frame", (double)ref.frame);
		put("atlas_size", (double)ref.atlas->size);
		put("rect_x", (double)sub.texture_left);
		put("rect_y", (double)sub.texture_top);
		put("rect_w", (double)sub.texture_width);
		put("rect_h", (double)sub.texture_height);
		put("logical_w", (double)sub.texture_width);
		put("logical_h", (double)sub.texture_height);
		put("rotated", sub.is_rotated ? 1 : 0);
		put("orig_x", (double)sub.orig_x);
		put("orig_y", (double)sub.orig_y);
		put("blank", 0);
		put("u0", uv[0]); put("v0", uv[1]);
		put("u1", uv[2]); put("v1", uv[3]);
		put("u2", uv[4]); put("v2", uv[5]);
		put("u3", uv[6]); put("v3", uv[7]);
		return (gm_real)map;
	}
	simple_catch("atlas_texture_get_info", -1)
}

exp_real atlas_texture_get_uv_corners(gm_real texid, gm_real list_id)
{
	try
	{
		if (texid < 0 || list_id < 0)
			return gfalse;

		float uv[8] = {};
		if (is_native_texture_id(texid))
		{
			uv[0] = 0; uv[1] = 0;
			uv[2] = 1; uv[3] = 0;
			uv[4] = 1; uv[5] = 1;
			uv[6] = 0; uv[7] = 1;
		}
		else
		{
			virtual_texture_ref ref;
			if (!resolve_virtual_texture((uint)texid, ref))
				return gfalse;
			if (!ref.blank && ref.sub != nullptr)
			{
				if (ref.atlas == nullptr)
					return gfalse;
				atlas_sub_image_uv_corners(*ref.sub, ref.atlas->size, uv);
			}
		}

		gm::ds_list_clear((int)list_id);
		for (int i = 0; i < 8; ++i)
			gm::ds_list_add((int)list_id, (gm_real)uv[i]);
		return gtrue;
	}
	simple_catch("atlas_texture_get_uv_corners", gfalse)
}

exp_real atlas_texture_get_uv_transform(gm_real texid, gm_real list_id)
{
	try
	{
		if (texid < 0 || list_id < 0)
			return gfalse;

		float m[6] = {};
		if (is_native_texture_id(texid))
		{
			m[0] = 1; m[1] = 0;
			m[2] = 0; m[3] = 1;
			m[4] = 0; m[5] = 0;
		}
		else
		{
			virtual_texture_ref ref;
			if (!resolve_virtual_texture((uint)texid, ref))
				return gfalse;
			if (!ref.blank && ref.sub != nullptr)
			{
				if (ref.atlas == nullptr)
					return gfalse;
				atlas_sub_image_uv_transform(*ref.sub, ref.atlas->size, m);
			}
		}

		gm::ds_list_clear((int)list_id);
		for (int i = 0; i < 6; ++i)
			gm::ds_list_add((int)list_id, (gm_real)m[i]);
		return gtrue;
	}
	simple_catch("atlas_texture_get_uv_transform", gfalse)
}

exp_real texture_exists(gm_real texid)
{
	try
	{
		if (texid < 0)
			return gfalse;
		if (is_native_texture_id(texid))
			return gmapi->GetDirect3DTexture((int)texid) != nullptr ? gtrue : gfalse;

		auto it = game_textures.find((uint)texid);
		return (it != game_textures.end() && it->second != nullptr) ? gtrue : gfalse;
	}
	simple_catch("texture_exists", gfalse)
}

#pragma endregion

#pragma region Configs

exp_real texture_atlas_set_crop(gm_real crop)
{
	gm::crop_blank = (crop >= 0.5);
	return gtrue;
}

exp_real texture_atlas_get_crop() { return gm::crop_blank; }

exp_real texture_atlas_set_amplificate(gm_real ampl)
{
	texture_atlas::texture_amplify_mask = (ampl >= 0.5) ? ATLAS_BAND_ALL : 0;
	return gtrue;
}

exp_real texture_atlas_get_amplificate()
{
	return texture_atlas::texture_amplify_mask == ATLAS_BAND_ALL;
}

exp_real texture_atlas_set_amplificate_mask(gm_real mask)
{
	texture_atlas::texture_amplify_mask = (uint)mask & ATLAS_BAND_ALL;
	return gtrue;
}

exp_real texture_atlas_get_amplificate_mask()
{
	return texture_atlas::texture_amplify_mask;
}

exp_real texture_atlas_set_amplificate_mask_frames(gm_real list)
{
	texture_atlas::texture_amplify_mask_frames.clear();
	if (list != 0)
	{
		int size = gm::ds_list_size((int)list);
		for (int i = 0; i < size; ++i)
			texture_atlas::texture_amplify_mask_frames.push_back(
				(uint)gm::ds_list_find_value((int)list, i) & ATLAS_BAND_ALL);
	}
	return gtrue;
}

exp_real texture_atlas_set_origin(gm_real id, gm_real x, gm_real y)
{
	try
	{
		// 原生精灵委托原生行为；图集图像按多帧统一生效设置原点。
		// 图集侧只改元数据不动像素，burn 前后与缓存加载后均可调用
		if (id < IMAGE_START_POSITION)
		{
			gm::sprite_set_offset((int)id, (int)x, (int)y);
			return gtrue;
		}

		// find 守卫：id 无效时静默返 0，不弹错误框（setter 的文档契约）
		auto it = game_images.find((uint)id);
		if (it == game_images.end())
			return 0;
		texture_atlas::images* image = it->second;
		for (auto& sub : image->frames)
		{
			if (sub == nullptr)  // 空白帧
				continue;
			sub->orig_x = (int)x;
			sub->orig_y = (int)y;
		}
		return gtrue;
	}
	simple_catch("texture_atlas_set_origin", 0)
}

#pragma endregion