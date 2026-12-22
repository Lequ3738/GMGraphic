#pragma once
#include "load_resources.h"
#include "MaxRectsBinPack.h"
#include "../main.h"

constexpr uint IMAGE_START_POSITION = 100000;
constexpr uint TEXTURE_START_POSITION = 1000000;

// 子图边带的逐边写入策略：bit0..3 = 源图左/右/上/下边。
// 0 = 写边缘 RGB 并清 alpha（保色淡出），1 = 复制边缘整像素（边缘扩张）。
constexpr uint ATLAS_BAND_LEFT = 0x1;
constexpr uint ATLAS_BAND_RIGHT = 0x2;
constexpr uint ATLAS_BAND_TOP = 0x4;
constexpr uint ATLAS_BAND_BOTTOM = 0x8;
constexpr uint ATLAS_BAND_ALL = 0xF;

struct copy_image_rect
{
	uint draw_x = 0;
	uint draw_y = 0;
	uint texture_width = 0;
	uint texture_height = 0;

	uint bleed_x = 0;
	uint bleed_y = 0;
	uint image_width = 0;
	uint image_height = 0;

	bool is_rotated = false;
	uint amplify_mask = 0;  // 本子图边带的逐边写入策略（加入图集时从 texture_amplify_mask 快照）
};

/// 纹理图集结构体。
struct texture_atlas
{
	/// 纹理图集图片结构体。
	struct images
	{
		/// 图片位置结构体
		struct sub_image
		{
			uint texture_left = 0;
			uint texture_top = 0;
			uint texture_width = 0;  // width 和 height 都按照未进行旋转的情况进行存储
			uint texture_height = 0; // 这里存储的是经过裁剪后的宽高

			int orig_x = 0;  // 该偏移为相对 texture_left 的，可以为负
			int orig_y = 0;  // 该偏移为相对 texture_top 的，可以为负

			bool is_rotated = false;  // 是否在图集中旋转了 90 度存储

			// 虚拟纹理 ID，可在所有纹理图集中通过该 ID 找到该唯一图像。
			// 为了和 GM8 内部的 texture ID 区分，从 100,000 开始计数。
			uint texture_id = 0;
			uint image_id = 0;  // 该子图像所属的 images ID

			sub_image(uint left, uint top, uint width, uint height, int ox, int oy, 
				bool is_rotated, uint texture_id, uint image_id) : 
				texture_left(left), texture_top(top), texture_width(width), 
				texture_height(height), orig_x(ox), orig_y(oy), is_rotated(is_rotated), 
				texture_id(texture_id), image_id(image_id) {}

			sub_image() = delete;
		};

		uint image_width = 0;  // 图像的虚拟宽，为实际使用的时候的宽
		uint image_height = 0; // 图像的虚拟高

		using sub_image_ptr = std::unique_ptr<sub_image>;
		std::vector<sub_image_ptr> frames;

		// 逐帧对应的虚拟纹理 ID（含空白帧），用于资源销毁时清理 game_textures 与解析帧元数据
		std::vector<uint> frame_texture_ids;

		// draw_* 相关函数使用的 ID。
		// 为了和 GM8 内部的 Sprite 和 Background ID 区分，从 100,000 开始计数。
		uint image_id = 0;
		uint atlas_id = 0;  // 该图像所在的纹理图集 ID
		std::string name;

		images(uint width, uint height, std::vector<sub_image_ptr> frames, 
			uint image_id, uint atlas_id) : image_width(width), image_height(height), 
			frames(std::move(frames)), image_id(image_id), atlas_id(atlas_id) {}

		images() = delete;
	};

	uint size = 0;							// 该纹理图集的边长
	std::vector<uchar> data;				// 纹理图集的 ARGB 数据

	// 缓存加载来源路径（不含扩展名）；data 清空后整设备重建靠它重新解码 .png
	std::string source_path;

	using images_ptr = std::unique_ptr<images>;
	std::vector<images_ptr> images_list;	// 该纹理图集包含的图片
	rbp::MaxRectsBinPack bin;				// 用于计算打包位置的矩形打包器

	void* texture = nullptr;				// 该图集对应的 GPU 纹理(不透明: D3D8/9 纹理对象)

	uint id = 0;							// 纹理图集 ID

	// 当前的边带写入策略（ATLAS_BAND_* 位组合），add_image 时快照进各子图
	static uint texture_amplify_mask;

	// 逐帧边带写入策略，按帧序与 texture_amplify_mask 对应；为空表示所有帧共用 texture_amplify_mask
	static std::vector<uint> texture_amplify_mask_frames;

	/// 创建新的纹理图集。size: 256/512/1024/2048；id: game_texture_atlas 的 ID。
	texture_atlas(uint size, uint id);

	/// 默认构造函数，不允许使用。
	texture_atlas() = delete;

	/// 该结构体的析构函数。
	~texture_atlas();

	/// 添加图像文件（非 GM 已导入的 Sprite/Background）。仅支持 gmspr/png。成功返回 ID，否则 -1。
	static gm::sprite decode_image(const std::string& image_file);

	/// 添加已导入 GM 的 Sprite。添加后不会自动删除，需调用 gm::sprite_delete。
	/// 成功返回 ID，否则 -1。
	static gm::sprite decode_sprite(uint id);

	/// 添加已导入 GM 的 Background。添加后不会自动删除，需调用 gm::background_delete。
	/// 成功返回 ID，否则 -1。
	static gm::sprite decode_background(uint id);
	
	int add_image(gm::sprite& spr);

	/// 将纹理图集数据上传至 GPU。del_memdata=true 时删除内存数据并使图集变为只读。
	bool burn(bool del_memdata = true);

	/// 将纹理图集保存至 png 文件（需先调用 burn）。file_path 不含扩展名。
	void save(path& file_path) const;

	/// 从文件加载纹理图集数据，加载后图集变为只读。file_path 不含扩展名。
	std::vector<images*> load(path& file_path);

	/// 指示该纹理图集是否为只读模式
	inline bool read_only() const
	{
		return texture != nullptr && data.empty();
	}

private:
	void add_image_to_memory(std::vector<uchar>& image_data, copy_image_rect& rect);
};

extern std::unordered_map<uint, std::unique_ptr<texture_atlas>> game_texture_atlas;
extern std::unordered_map<uint, texture_atlas::images*> game_images;
extern std::unordered_map<uint, texture_atlas::images::sub_image*> game_textures;

// 整设备重建后的图集纹理恢复(见 texture_atlas.cpp; GMDirectX9 reset 回调使用)。
void texture_atlas_on_device_recreated();

// 子图逻辑 UV [0,1] 到图集 UV 的仿射变换系数 [m00,m01,m10,m11,tx,ty]（内部助手，不导出）。
void atlas_sub_image_uv_transform(const texture_atlas::images::sub_image& sub,
	uint atlas_size, float out[6]);
// 子图四角图集 UV [u0,v0..u3,v3]，顺序 TL,TR,BR,BL（内部助手，不导出）。
void atlas_sub_image_uv_corners(const texture_atlas::images::sub_image& sub,
	uint atlas_size, float out[8]);

// ==================== Export Functions ====================
exp_real texture_atlas_auto_start();
exp_real texture_atlas_auto_add_file(gm_string file);
exp_real texture_atlas_auto_add_sprite(gm_real spr);
exp_real texture_atlas_auto_add_background(gm_real back);
exp_real texture_atlas_auto_finish(gm_real dont_twice);

exp_real texture_atlas_create(gm_real size);
exp_real texture_atlas_delete(gm_real id);
exp_real texture_atlas_add_file(gm_real id, gm_string file);
exp_real texture_atlas_add_sprite(gm_real id, gm_real spr);
exp_real texture_atlas_add_background(gm_real id, gm_real back);
exp_real texture_atlas_burn(gm_real id, gm_real del_memdata);
exp_real texture_atlas_save(gm_real id, gm_string file_path);
exp_real texture_atlas_load(gm_string file_path);

exp_real texture_atlas_count();
exp_real texture_atlas_exists(gm_real id);
exp_real texture_atlas_find_first();
exp_real texture_atlas_find_next(gm_real id);
exp_real texture_atlas_find_last();

exp_real texture_atlas_get_image_count(gm_real atlas_id);
exp_real image_get_texture_atlas(gm_real image_id);
exp_real texture_atlas_get_image(gm_real atlas_id, gm_real pos);
exp_real texture_get_image(gm_real texture_id);
exp_real atlas_sprite_get_texture(gm_real spr, gm_real subimg);
exp_real atlas_background_get_texture(gm_real back);
exp_real atlas_sprite_get_width(gm_real id);
exp_real atlas_sprite_get_height(gm_real id);
exp_real atlas_background_get_width(gm_real id);
exp_real atlas_background_get_height(gm_real id);
exp_real atlas_texture_get_width(gm_real id);
exp_real atlas_texture_get_height(gm_real id);
exp_real texture_get_atlas_x(gm_real id);
exp_real texture_get_atlas_y(gm_real id);

exp_real texture_atlas_set_crop(gm_real crop);
exp_real texture_atlas_get_crop();
exp_real texture_atlas_set_amplificate(gm_real ampl);
exp_real texture_atlas_get_amplificate();
exp_real texture_atlas_set_amplificate_mask(gm_real mask);
exp_real texture_atlas_get_amplificate_mask();
exp_real texture_atlas_set_amplificate_mask_frames(gm_real list);
exp_real texture_atlas_set_origin(gm_real id, gm_real x, gm_real y);

exp_real texture_atlas_get_size(gm_real atlas_id);
exp_real texture_get_atlas_size(gm_real texid);
exp_real texture_get_frame(gm_real texid);
exp_real atlas_texture_is_rotated(gm_real texid);
exp_real atlas_texture_is_blank(gm_real texid);
exp_real atlas_texture_get_xoffset(gm_real texid);
exp_real atlas_texture_get_yoffset(gm_real texid);
exp_real atlas_texture_get_info(gm_real texid);
exp_real atlas_texture_get_uv_corners(gm_real texid, gm_real list_id);
exp_real atlas_texture_get_uv_transform(gm_real texid, gm_real list_id);
exp_real texture_exists(gm_real texid);