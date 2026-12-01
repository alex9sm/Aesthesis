#include "vk_pch.hpp"

#include "api.hpp"
#include "gltf.hpp"
#include "font.hpp"
#include "frustum.hpp"
#include "vk_init.hpp"
#include "vk_frame.hpp"
#include "vk_mesh.hpp"
#include "vk_upload.hpp"
#include "vk_shadow.hpp"
#include "vk_depth_prepass.hpp"
#include "vk_gbuffer.hpp"
#include "vk_lighting.hpp"
#include "vk_sky.hpp"
#include "platform.hpp"
#include "vk_debug.hpp"
#include "vk_draw2d.hpp"
#include "vk_globals.hpp"
#include "vk_instance.hpp"
#include "vk_skinning.hpp"
#include "vk_lights.hpp"
#include "vk_texture.hpp"
#include "vk_cubemap.hpp"
#include "vk_ibl.hpp"
#include "vk_material.hpp"
#include "vk_swapchain.hpp"
#include "memory.hpp"
#include "log.hpp"

namespace renderer {

	struct PendingDraw {
		MeshHandle     mesh;
		MaterialHandle material;
		mat4           model;
		vec4           tint;
		bool           casts_shadow;
	};

	static PendingDraw draw_queue[vk::MAX_DRAWS_PER_FRAME];
	static u32 draw_count = 0;

	static mat4 frame_view = {};
	static mat4 frame_projection = {};
	static bool frame_active = false;
	static mat4 frame_cascade_vp[vk::CASCADE_COUNT] = {};
	static mat4 frame_spot_vp[vk::SPOT_SHADOW_SLOTS] = {};
	static u32  spot_shadow_count = 0;
	static Frustum frame_frustum = {};

	static u32 g_debug_mode = DEBUG_FINAL;
	static f32 g_exposure   = 1.0f;
	static SkyMode       g_sky_mode = SkyMode::Environment;
	static ProceduralSky g_sky      = {};

	// persistent sun state. defaults provide a sane fallback if the scene
	// never calls set_sun (white light, straight down, low intensity).
	struct Sun { vec3 dir; vec3 color; f32 intensity; };
	static Sun g_sun     = { { 0.0f, 1.0f, 0.0f }, { 1.0f, 1.0f, 1.0f }, 1.0f };
	static Sun g_sky_sun = { { 0.0f, 1.0f, 0.0f }, { 1.0f, 1.0f, 1.0f }, 0.0f };  // derived from g_sky

	static const Sun& active_sun() {
		return g_sky_mode == SkyMode::Procedural ? g_sky_sun : g_sun;
	}

	// --- model slot table ---

	static constexpr u32 MAX_MODELS = 64;

	struct ModelNode {
		MeshHandle     mesh;
		MaterialHandle material;
		mat4           local_transform;
		u32            object_index;
	};

	// a model exclusively owns the textures/materials/meshes it created
	struct ModelInternal {
		ModelNode*      nodes;
		u32             node_count;
		TextureHandle*  textures;
		u32             texture_count;
		MaterialHandle* materials;
		u32             material_count;
		MeshHandle*     meshes;
		u32             mesh_count;
		bool            in_use;
	};

	static ModelInternal models[MAX_MODELS] = {};

	// --- skinned instance slot table ---

	static constexpr u32 MAX_SKINNED = 16;

	struct SkinnedInternal {
		ModelHandle model;
		MeshHandle* meshes;   // per model node: its skinned copy, INVALID_MESH for rigid nodes
		bool        in_use;
	};

	static SkinnedInternal skinned[MAX_SKINNED] = {};

	// --- font slot table ---

	static constexpr u32 MAX_FONTS = 8;

	struct FontInternal {
		bool          in_use;
		TextureHandle atlas_tex;     // bindless texture slot of the SDF atlas
		f32           pixel_height;
		f32           ascent;
		f32           descent;
		f32           line_gap;
		i32           tex_w;
		i32           tex_h;
		font::GlyphInfo glyphs[font::NUM_CHARS];
	};

	static FontInternal fonts[MAX_FONTS] = {};

	static ModelHandle alloc_model_slot() {
		for (u32 i = 0; i < MAX_MODELS; i++) {
			if (!models[i].in_use) return i;
		}
		return INVALID_MODEL;
	}

	static FontHandle alloc_font_slot() {
		for (u32 i = 0; i < MAX_FONTS; i++) {
			if (!fonts[i].in_use) return i;
		}
		return INVALID_FONT;
	}

	// --- init / shutdown ---

	bool init() {
		if (!vk::init()) {
			logger::fatal("Failed to initialize Vulkan");
			return false;
		}
		memory::set(models, 0, sizeof(models));
		memory::set(fonts, 0, sizeof(fonts));
		logger::info("Renderer initialized");
		return true;
	}

	void shutdown() {
		for (u32 i = 0; i < MAX_SKINNED; i++) destroy_skinned(i);
		for (u32 i = 0; i < MAX_MODELS; i++) unload_model(i);

		// fonts release their bindless texture slot only — vk::shutdown will
		// tear down all remaining textures regardless.
		memory::set(fonts, 0, sizeof(fonts));

		vk::shutdown();
		logger::info("Renderer shutdown");
	}

	// --- meshes ---

	MeshHandle load_mesh(const char* path) {
		MeshData data = {};
		if (!load_gltf(path, &data)) return INVALID_MESH;

		MeshHandle handle = vk::create_mesh(data);
		free_mesh_data(&data);
		return handle;
	}

	void unload_mesh(MeshHandle handle) {
		vk::wait_idle();
		vk::destroy_mesh(handle);
	}

	// --- textures ---

	TextureHandle load_texture(const char* path, bool srgb) {
		return vk::load_texture(path, srgb);
	}

	void unload_texture(TextureHandle handle) {
		vk::wait_idle();
		vk::unload_texture(handle);
	}

	// --- cubemaps ---

	CubemapHandle load_cubemap(const char* name, f32 intensity) {
		return vk::load_cubemap(name, intensity);
	}

	void unload_cubemap(CubemapHandle handle) {
		vk::unload_cubemap(handle);
	}

	void set_environment_cubemap(CubemapHandle handle) {
		vk::set_environment_cubemap(handle);
	}

	void clear_environment_cubemap() {
		vk::set_environment_cubemap(vk::INVALID_CUBEMAP);
	}

	void set_sky_mode(SkyMode mode) {
		g_sky_mode = mode;
	}

	void set_procedural_sky(const ProceduralSky& sky) {
		g_sky = sky;
		g_sky.turbidity = sky.turbidity < 2.0f ? 2.0f : (sky.turbidity > 10.0f ? 10.0f : sky.turbidity);
		g_sky.intensity = sky.intensity > 0.0f ? sky.intensity : 0.0f;

		// arc from +X (rise) through the noon peak (leaning -Z) to -X (set), then turned by azimuth
		f32 a  = (sky.time - 6.0f) / 12.0f * PI;
		f32 el = to_radians(sky.max_elevation);
		vec3 d = { math::cos(a), math::sin(a) * math::sin(el), -math::sin(a) * math::cos(el) };
		f32 ca = math::cos(to_radians(sky.azimuth)), sa = math::sin(to_radians(sky.azimuth));
		g_sky_sun.dir = { d.x * ca + d.z * sa, d.y, d.z * ca - d.x * sa };

		// Beer-Lambert over the Rozenberg air mass, relative to the zenith so noon sun is white.
		// Rayleigh + Angstrom aerosol (Preetham's beta(T)) optical depths at 680/550/440 nm
		f32 y    = d.y > 0.0f ? d.y : 0.0f;
		f32 m    = 1.0f / (y + 0.025f * math::exp2(-11.0f * y * 1.442695f));
		f32 beta = 0.04608f * g_sky.turbidity - 0.04586f;
		auto transmit = [&](f32 rayleigh, f32 aerosol) {
			return math::exp2(-(m - 1.0f) * (rayleigh + beta * aerosol) * 1.442695f);
		};
		g_sky_sun.color     = { transmit(0.041f, 1.651f), transmit(0.098f, 2.175f), transmit(0.243f, 2.908f) };
		g_sky_sun.intensity = d.y > 0.0f ? sky.strength : 0.0f;
	}

	// --- materials ---

	MaterialHandle create_material(const MaterialDesc& desc) {
		vk::MaterialDescGPU g = {};
		g.albedo_idx = (desc.albedo == INVALID_TEXTURE) ? DEFAULT_ALBEDO : desc.albedo;
		g.normal_idx = (desc.normal == INVALID_TEXTURE) ? DEFAULT_NORMAL : desc.normal;
		g.orm_idx    = (desc.orm    == INVALID_TEXTURE) ? DEFAULT_ORM    : desc.orm;
		g.base_color_factor = desc.base_color_factor;
		g.metallic_factor   = desc.metallic_factor;
		g.roughness_factor  = desc.roughness_factor;
		g.normal_scale      = desc.normal_scale;
		return vk::create_material(g);
	}

	void unload_material(MaterialHandle handle) {
		vk::wait_idle();
		vk::unload_material(handle);
	}

	MaterialHandle default_material() {
		return DEFAULT_MATERIAL_HANDLE;
	}

	// --- models ---

	ModelHandle load_model(const char* path) {
		GltfModel gm = {};
		if (!load_gltf_model(path, &gm)) {
			return INVALID_MODEL;
		}
		ModelHandle handle = load_model(gm);
		free_gltf_model(&gm);
		return handle;
	}

	ModelHandle load_model(const GltfModel& gm) {
		ModelHandle slot = alloc_model_slot();
		if (slot == INVALID_MODEL) {
			logger::error("Out of model slots");
			return INVALID_MODEL;
		}

		/* One upload batch for the whole model.Every texture and mesh upload
		below joins it, so the model costs a single submit instead of one
		queue stall per buffer */
		vk::begin_upload();

		// 1. textures
		TextureHandle* texture_handles = nullptr;
		if (gm.texture_count > 0) {
			texture_handles = (TextureHandle*)memory::malloc(sizeof(TextureHandle) * gm.texture_count);
			for (u32 i = 0; i < gm.texture_count; i++) {
				texture_handles[i] = load_texture(gm.textures[i].path, gm.textures[i].srgb);
				if (texture_handles[i] == INVALID_TEXTURE) {
					texture_handles[i] = DEFAULT_ALBEDO;
				}
			}
		}

		// 2. materials
		MaterialHandle* material_handles = nullptr;
		if (gm.material_count > 0) {
			material_handles = (MaterialHandle*)memory::malloc(sizeof(MaterialHandle) * gm.material_count);
			for (u32 i = 0; i < gm.material_count; i++) {
				const GltfMaterial& src = gm.materials[i];
				MaterialDesc desc = {};
				desc.albedo = (src.albedo_index == (u32)~0u) ? DEFAULT_ALBEDO : texture_handles[src.albedo_index];
				desc.normal = (src.normal_index == (u32)~0u) ? DEFAULT_NORMAL : texture_handles[src.normal_index];
				desc.orm    = (src.orm_index    == (u32)~0u) ? DEFAULT_ORM    : texture_handles[src.orm_index];
				desc.base_color_factor = src.base_color_factor;
				desc.metallic_factor   = src.metallic_factor;
				desc.roughness_factor  = src.roughness_factor;
				desc.normal_scale      = src.normal_scale;
				material_handles[i] = create_material(desc);
				if (material_handles[i] == INVALID_MATERIAL) {
					material_handles[i] = DEFAULT_MATERIAL_HANDLE;
				}
			}
		}

		// 3. meshes (per primitive)
		MeshHandle* prim_handles = nullptr;
		if (gm.primitive_count > 0) {
			prim_handles = (MeshHandle*)memory::malloc(sizeof(MeshHandle) * gm.primitive_count);
			for (u32 i = 0; i < gm.primitive_count; i++) {
				if (gm.primitives[i].mesh.vertex_count == 0) {
					prim_handles[i] = INVALID_MESH;
					continue;
				}
				prim_handles[i] = vk::create_mesh(gm.primitives[i].mesh);
			}
		}

		vk::end_upload();

		// 4. nodes — collapse to {mesh, material, transform} triples
		ModelInternal& mi = models[slot];
		mi.in_use = true;
		mi.node_count = 0;
		mi.textures = texture_handles;
		mi.texture_count = gm.texture_count;
		mi.materials = material_handles;
		mi.material_count = gm.material_count;
		mi.meshes = prim_handles;
		mi.mesh_count = gm.primitive_count;
		mi.nodes = (gm.node_count > 0)
			? (ModelNode*)memory::malloc(sizeof(ModelNode) * gm.node_count)
			: nullptr;

		for (u32 i = 0; i < gm.node_count; i++) {
			const GltfNode& gn = gm.nodes[i];
			if (gn.primitive_index >= gm.primitive_count) continue;
			MeshHandle mh = prim_handles ? prim_handles[gn.primitive_index] : INVALID_MESH;
			if (mh == INVALID_MESH) continue;

			MaterialHandle matp = DEFAULT_MATERIAL_HANDLE;
			if (gn.material_index != (u32)~0u && material_handles) {
				matp = material_handles[gn.material_index];
			}

			mi.nodes[mi.node_count++] = { mh, matp, gm.objects[gn.object_index].world_transform, gn.object_index };
		}

		return slot;
	}

	void unload_model(ModelHandle handle) {
		if (handle >= MAX_MODELS) return;
		ModelInternal& mi = models[handle];
		if (!mi.in_use) return;

		vk::wait_idle();
		// load failures fall back to engine-reserved slots, which must never be freed
		for (u32 i = 0; i < mi.mesh_count; i++) vk::destroy_mesh(mi.meshes[i]);
		for (u32 i = 0; i < mi.material_count; i++) {
			if (mi.materials[i] != DEFAULT_MATERIAL_HANDLE) vk::unload_material(mi.materials[i]);
		}
		for (u32 i = 0; i < mi.texture_count; i++) {
			if (mi.textures[i] > DEFAULT_ORM) vk::unload_texture(mi.textures[i]);
		}

		if (mi.nodes)     memory::free(mi.nodes);
		if (mi.meshes)    memory::free(mi.meshes);
		if (mi.materials) memory::free(mi.materials);
		if (mi.textures)  memory::free(mi.textures);
		mi = {};
	}

	// --- skinned instances ---

	SkinnedHandle create_skinned(ModelHandle model) {
		if (model >= MAX_MODELS || !models[model].in_use) return INVALID_SKINNED;
		SkinnedHandle slot = 0;
		while (slot < MAX_SKINNED && skinned[slot].in_use) slot++;
		if (slot == MAX_SKINNED) {
			logger::error("Out of skinned instance slots");
			return INVALID_SKINNED;
		}

		const ModelInternal& mi = models[model];
		SkinnedInternal& si = skinned[slot];
		si.model  = model;
		si.in_use = true;
		si.meshes = (MeshHandle*)memory::malloc(sizeof(MeshHandle) * (mi.node_count + 1));

		vk::begin_upload();
		for (u32 i = 0; i < mi.node_count; i++) {
			const vk::MeshGPU* m = vk::get_mesh(mi.nodes[i].mesh);
			si.meshes[i] = (m && m->skin_buffer) ? vk::create_skinned_mesh(mi.nodes[i].mesh) : INVALID_MESH;
		}
		vk::end_upload();
		return slot;
	}

	void destroy_skinned(SkinnedHandle handle) {
		if (handle >= MAX_SKINNED || !skinned[handle].in_use) return;
		SkinnedInternal& si = skinned[handle];
		vk::wait_idle();
		for (u32 i = 0; i < models[si.model].node_count; i++) vk::destroy_skinned_mesh(si.meshes[i]);
		memory::free(si.meshes);
		si = {};
	}

	// --- lighting ---

	void set_sun(vec3 direction, vec3 color, f32 intensity) {
		f32 len_sq = direction.x * direction.x + direction.y * direction.y + direction.z * direction.z;
		g_sun.dir = (len_sq > 0.0f) ? normalize(direction) : vec3{ 0.0f, 1.0f, 0.0f };
		g_sun.color = color;
		g_sun.intensity = intensity;
	}

	// shadow_vp != nullptr requests an atlas slot; shadow_texel = world texel size per unit distance
	static void push_light(vec3 position, vec3 color, f32 range, f32 intensity, f32 source_radius,
		vec3 direction, f32 cos_outer, f32 cone_scale, const mat4* shadow_vp = nullptr, f32 shadow_texel = 0.0f)
	{
		if (!frame_active) return;
		// the light's range sphere bounds everything it can reach, spots included
		if (!frustum_test_sphere(frame_frustum, position, range)) return;

		bool shadowed = shadow_vp && spot_shadow_count < vk::SPOT_SHADOW_SLOTS;
		static bool warned_shadow = false;
		if (shadow_vp && !shadowed && !warned_shadow) {
			logger::error("More than %u visible shadowed spots; extras unshadowed", vk::SPOT_SHADOW_SLOTS);
			warned_shadow = true;
		}

		vk::LightGPU l = {};
		l.position_range    = { position.x, position.y, position.z, range };
		l.color_source      = { color.x * intensity, color.y * intensity, color.z * intensity, source_radius };
		l.direction_cos_out = { direction.x, direction.y, direction.z, cos_outer };
		l.params            = { cone_scale, shadowed ? (f32)spot_shadow_count : -1.0f, shadow_texel, 0.0f };
		static bool warned = false;
		if (vk::push_light(l) == UINT32_MAX) {
			if (!warned) logger::error("More than %u visible lights; extras dropped", vk::MAX_LIGHTS);
			warned = true;
			return;
		}
		if (shadowed) frame_spot_vp[spot_shadow_count++] = *shadow_vp;
	}

	void submit_point_light(vec3 position, vec3 color, f32 range, f32 intensity, f32 source_radius) {
		push_light(position, color, range, intensity, source_radius, { 0.0f, 0.0f, 0.0f }, -2.0f, 1.0f);
	}

	void submit_spot_light(vec3 position, vec3 color, f32 range, f32 intensity, f32 source_radius,
		vec3 direction, f32 inner_deg, f32 outer_deg, bool casts_shadow)
	{
		if (dot(direction, direction) <= 0.0f) return;
		// the shadow frustum's fov is 2 * outer, which has to stay well short of 180
		if (casts_shadow && outer_deg > 80.0f) outer_deg = 80.0f;
		vec3 dir = normalize(direction);
		f32 outer = to_radians(outer_deg);
		f32 cos_outer = math::cos(outer);
		f32 cos_inner = math::cos(to_radians(inner_deg < outer_deg ? inner_deg : outer_deg));
		f32 span = cos_inner - cos_outer;
		f32 cone_scale = 1.0f / (span > 1e-4f ? span : 1e-4f);

		if (!casts_shadow) {
			push_light(position, color, range, intensity, source_radius, dir, cos_outer, cone_scale);
			return;
		}
		vec3 up = { 0.0f, 1.0f, 0.0f };
		if (math::abs(dir.y) > 0.99f) up = { 0.0f, 0.0f, 1.0f };
		// the cone is inscribed in the square frustum, so the whole lit area lands in the tile
		mat4 vp = mat4_perspective_vk(2.0f * outer, 1.0f, vk::SPOT_SHADOW_NEAR, range)
			* mat4_look_at(position, position + dir, up);
		f32 texel = 2.0f * math::tan(outer) / (f32)vk::SPOT_TILE_SIZE;
		push_light(position, color, range, intensity, source_radius, dir, cos_outer, cone_scale, &vp, texel);
	}

	// --- frame ---

	void begin_frame(const mat4& view, const mat4& projection) {
		frame_view = view;
		frame_projection = projection;
		draw_count = 0;
		spot_shadow_count = 0;
		frame_active = vk::begin_frame();
		frame_frustum = build_frustum(view, projection);

		if (frame_active) {
			vk::reset_lights();

			vk::Swapchain& sc = vk::swapchain();

			vk::GlobalUBO g = {};
			g.view = view;
			g.proj = projection;
			g.inv_view = mat4_inverse(view);
			g.inv_proj = mat4_inverse(projection);

			f32 z_near, z_far;
			mat4_extract_perspective_vk(projection, &z_near, &z_far);

			// camera world position is the translation column of inv_view; pack z_near in .w
			g.cam_pos   = { g.inv_view.col[3][0], g.inv_view.col[3][1], g.inv_view.col[3][2], z_near };
			const Sun& sun = active_sun();
			g.sun_dir   = { sun.dir.x, sun.dir.y, sun.dir.z, z_far };
			g.sun_color = { sun.color.x, sun.color.y, sun.color.z, sun.intensity };

			f32 w = (f32)sc.extent.width;
			f32 h = (f32)sc.extent.height;
			g.viewport_size = { w, h, w > 0 ? 1.0f / w : 0.0f, h > 0 ? 1.0f / h : 0.0f };

			g.misc = { 0.0f, 0.0f, 0.0f, 0.0f };
			g.sky_params = { (f32)platform::time_seconds(), g_sky.time, to_radians(g_sky.azimuth), 0.0f };

			vk::compute_cascades(view, projection, sun.dir, g.cascade_view_proj, g.cascade_splits);
			for (u32 i = 0; i < vk::CASCADE_COUNT; i++) frame_cascade_vp[i] = g.cascade_view_proj[i];

			vk::update_globals(g);
		}
	}

	void submit_mesh(MeshHandle mesh, MaterialHandle material,
		const mat4& model, vec4 tint, bool casts_shadow)
	{
		if (!frame_active) return;
		if (draw_count >= vk::MAX_DRAWS_PER_FRAME) return;
		MaterialHandle m = (material == INVALID_MATERIAL) ? DEFAULT_MATERIAL_HANDLE : material;
		draw_queue[draw_count++] = { mesh, m, model, tint, casts_shadow };
	}

	void submit_skinned(SkinnedHandle handle, const mat4& transform,
		const mat4* joints, u32 joint_count, const AABB& bounds, bool casts_shadow)
	{
		if (!frame_active) return;
		if (handle >= MAX_SKINNED || !skinned[handle].in_use) return;
		const SkinnedInternal& si = skinned[handle];
		const ModelInternal& mi = models[si.model];

		u32 offset = vk::push_joints(joints, joint_count);
		for (u32 i = 0; i < mi.node_count; i++) {
			const ModelNode& n = mi.nodes[i];
			MeshHandle out = si.meshes[i];
			if (out == INVALID_MESH) {
				submit_mesh(n.mesh, n.material, transform * n.local_transform, { 1.0f, 1.0f, 1.0f, 1.0f }, casts_shadow);
				continue;
			}
			// joint buffer full: the copy keeps last frame's pose
			if (offset != UINT32_MAX) {
				vk::queue_skinning(out, offset);
				vk::set_mesh_aabb(out, bounds);
			}
			submit_mesh(out, n.material, transform, { 1.0f, 1.0f, 1.0f, 1.0f }, casts_shadow);
		}
	}

	void submit_model(ModelHandle model, const mat4& transform, vec4 tint,
		const ObjectOverride* overrides, u32 override_count)
	{
		if (!frame_active) return;
		if (model >= MAX_MODELS) return;
		const ModelInternal& mi = models[model];
		if (!mi.in_use) return;

		for (u32 i = 0; i < mi.node_count; i++) {
			const ModelNode& n = mi.nodes[i];
			mat4 world = transform * n.local_transform;
			for (u32 o = 0; o < override_count; o++) {
				if (overrides[o].object_index == n.object_index) { world = overrides[o].world; break; }
			}
			submit_mesh(n.mesh, n.material, world, tint);
		}
	}

	static u32 build_batches(const PendingDraw* draws, u32 count,
		PendingDraw* scratch, vk::DrawBatch* out_batches)
	{
		u32 bucket[vk::MAX_MESHES] = {};
		for (u32 i = 0; i < count; i++) {
			MeshHandle m = draws[i].mesh;
			if (m == INVALID_MESH || m >= vk::MAX_MESHES) continue;
			bucket[m]++;
		}
		// prefix-sum the bucket counts into write offsets.
		u32 running = 0;
		for (u32 m = 0; m < vk::MAX_MESHES; m++) {
			u32 c = bucket[m];
			bucket[m] = running;
			running += c;
		}
		// scatter, preserving original order within each bucket (stable).
		u32 sorted_count = 0;
		for (u32 i = 0; i < count; i++) {
			MeshHandle m = draws[i].mesh;
			if (m == INVALID_MESH || m >= vk::MAX_MESHES) continue;
			scratch[bucket[m]++] = draws[i];
			sorted_count++;
		}

		u32 batch_count = 0;
		u32 run_start = 0;
		while (run_start < sorted_count) {
			MeshHandle run_mesh = scratch[run_start].mesh;
			u32 run_end = run_start + 1;
			while (run_end < sorted_count && scratch[run_end].mesh == run_mesh) {
				run_end++;
			}
			u32 first_instance = 0;
			u32 pushed = 0;
			for (u32 i = run_start; i < run_end; i++) {
				vk::InstanceData id = {};
				id.model = scratch[i].model;
				id.normal_matrix = vk::compute_normal_matrix(scratch[i].model);
				id.tint = scratch[i].tint;
				id.material_id = scratch[i].material;
				u32 idx = vk::push_instance(id);
				if (idx == UINT32_MAX) break;   // buffer full; emit the partial run
				if (pushed == 0) first_instance = idx;
				pushed++;
			}
			// nothing fit, so nothing will fit for the remaining runs either.
			if (pushed == 0) break;

			out_batches[batch_count++] = { run_mesh, first_instance, pushed };
			run_start = run_end;
		}
		return batch_count;
	}

	void end_frame() {
		if (!frame_active) return;

		VkCommandBuffer cmd = vk::current_cmd();
		u32 image_index = vk::current_swapchain_image();

		vk::reset_instances();

		// sun cascades first, then occupied spot slots; each culls casters against its own frustum
		static constexpr u32 MAX_SHADOW_VIEWS = vk::CASCADE_COUNT + vk::SPOT_SHADOW_SLOTS;
		static PendingDraw   shadow_visible[vk::MAX_DRAWS_PER_FRAME];
		static PendingDraw   shadow_scratch[vk::MAX_DRAWS_PER_FRAME];
		static vk::DrawBatch shadow_batches[MAX_SHADOW_VIEWS][vk::MAX_DRAWS_PER_FRAME];
		vk::ShadowView views[MAX_SHADOW_VIEWS] = {};

		// a zero-intensity sun contributes nothing, so its cascades aren't culled or rendered
		bool sun_on = active_sun().intensity > 0.0f;
		for (u32 v = sun_on ? 0 : vk::CASCADE_COUNT; v < vk::CASCADE_COUNT + spot_shadow_count; v++) {
			views[v].view_proj = v < vk::CASCADE_COUNT ? frame_cascade_vp[v] : frame_spot_vp[v - vk::CASCADE_COUNT];
			Frustum vf = frustum_from_vp(views[v].view_proj);
			u32 visible = 0;
			for (u32 r = 0; r < draw_count; r++) {
				if (draw_queue[r].casts_shadow && cull_test(vf, draw_queue[r].mesh, draw_queue[r].model)) {
					shadow_visible[visible++] = draw_queue[r];
				}
			}
			views[v].batches = shadow_batches[v];
			views[v].count = build_batches(shadow_visible, visible,
				shadow_scratch, shadow_batches[v]);
		}

		// frustum cull
		{
			const Frustum& f = frame_frustum;
			u32 w = 0;
			for (u32 r = 0; r < draw_count; r++) {
				if (cull_test(f, draw_queue[r].mesh, draw_queue[r].model)) {
					if (w != r) draw_queue[w] = draw_queue[r];
					w++;
				}
			}
			draw_count = w;
		}

		static PendingDraw sorted[vk::MAX_DRAWS_PER_FRAME];
		static vk::DrawBatch batches[vk::MAX_DRAWS_PER_FRAME];
		u32 batch_count = build_batches(draw_queue, draw_count, sorted, batches);

		// procedural sky.glsl is per unit sun strength
		f32 sky_intensity = g_sky_mode == SkyMode::Procedural ? g_sky.intensity * g_sky.strength : vk::environment_intensity();
		vk::patch_globals_misc({ (f32)vk::light_count(), sky_intensity, (f32)g_sky_mode, g_sky.turbidity });
		vk::patch_globals_spot_shadows(frame_spot_vp, spot_shadow_count);

		vk::execute_skinning(cmd);
		vk::execute_shadow_pass(cmd, sun_on ? views : nullptr);
		vk::execute_spot_shadow_pass(cmd, views + vk::CASCADE_COUNT, spot_shadow_count);
		vk::execute_depth_prepass(cmd, batches, batch_count);
		vk::execute_gbuffer_pass(cmd, batches, batch_count);
		vk::execute_lighting_pass(cmd);
		vk::execute_sky_pass(cmd);
		vk::execute_debug_pass(cmd, image_index, g_debug_mode, g_exposure);
		vk::execute_overlay_pass(cmd, image_index);

		vk::end_frame();
		frame_active = false;
	}

	// --- fonts ---

	FontHandle load_font(const char* path, f32 pixel_height) {
		FontHandle slot = alloc_font_slot();
		if (slot == INVALID_FONT) {
			logger::error("Out of font slots");
			return INVALID_FONT;
		}

		font::Atlas atlas = {};
		if (!font::generate_atlas(path, pixel_height, &atlas)) {
			return INVALID_FONT;
		}

		TextureHandle tex = vk::load_texture_pixels(atlas.bitmap, (u32)atlas.tex_w, (u32)atlas.tex_h);
		if (tex == INVALID_TEXTURE) {
			font::destroy(&atlas);
			logger::error("Failed to upload font atlas texture");
			return INVALID_FONT;
		}

		FontInternal& f = fonts[slot];
		f.in_use       = true;
		f.atlas_tex    = tex;
		f.pixel_height = atlas.pixel_height;
		f.ascent       = atlas.ascent;
		f.descent      = atlas.descent;
		f.line_gap     = atlas.line_gap;
		f.tex_w        = atlas.tex_w;
		f.tex_h        = atlas.tex_h;
		for (i32 i = 0; i < font::NUM_CHARS; i++) {
			f.glyphs[i] = atlas.glyphs[i];
		}

		font::destroy(&atlas);
		return slot;
	}

	void unload_font(FontHandle handle) {
		if (handle >= MAX_FONTS) return;
		FontInternal& f = fonts[handle];
		if (!f.in_use) return;
		if (f.atlas_tex != INVALID_TEXTURE) {
			unload_texture(f.atlas_tex);
		}
		memory::set(&f, 0, sizeof(f));
	}

	// --- 2D overlay ---

	void draw_2d_rect(f32 x, f32 y, f32 w, f32 h, vec4 color) {
		if (!frame_active) return;
		vk::draw2d_push_rect(x, y, w, h, color);
	}

	void draw_text(FontHandle font, const char* str, f32 x, f32 y, f32 scale, vec4 color) {
		if (!frame_active) return;
		if (!str) return;
		if (font >= MAX_FONTS) return;
		const FontInternal& f = fonts[font];
		if (!f.in_use) return;

		// baseline sits `ascent` pixels below the requested top-left pen origin
		f32 pen_x = x;
		f32 baseline_y = y + f.ascent * scale;

		for (const char* p = str; *p; p++) {
			i32 idx = (i32)(u8)*p - font::FIRST_CHAR;
			if (idx < 0 || idx >= font::NUM_CHARS) continue;

			const font::GlyphInfo& g = f.glyphs[idx];
			f32 x0 = pen_x      + g.xoff  * scale;
			f32 y0 = baseline_y + g.yoff  * scale;
			f32 x1 = pen_x      + g.xoff2 * scale;
			f32 y1 = baseline_y + g.yoff2 * scale;

			if (g.u1 > g.u0 && g.v1 > g.v0) {
				vk::draw2d_push_text_quad(x0, y0, x1, y1,
					g.u0, g.v0, g.u1, g.v1, color, f.atlas_tex);
			}

			pen_x += g.xadvance * scale;
		}
	}

	void set_exposure(f32 exposure) {
		g_exposure = (exposure > 0.0f) ? exposure : 0.0f;
	}

	void cycle_debug_mode() {
		g_debug_mode = (g_debug_mode + 1) % DEBUG_COUNT;
	}

	void set_debug_mode(u32 mode) {
		if (mode < DEBUG_COUNT) g_debug_mode = mode;
	}

	u32 debug_mode() { return g_debug_mode; }

}
