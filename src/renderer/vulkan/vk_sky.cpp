#include "vk_pch.hpp"
#include "vk_sky.hpp"
#include "vk_init.hpp"
#include "vk_memory.hpp"
#include "vk_upload.hpp"
#include "vk_targets.hpp"
#include "vk_globals.hpp"
#include "vk_pipeline.hpp"
#include "vk_mem_alloc.h"
#include "log.hpp"

namespace vk {

	static constexpr u32 NOISE_SIZE = 512;
	static constexpr u32 NOISE_MIPS = 10;

	static VkImage               noise_image     = VK_NULL_HANDLE;
	static VmaAllocation         noise_alloc     = {};
	static VkImageView           noise_view      = VK_NULL_HANDLE;
	static VkSampler             sampler         = VK_NULL_HANDLE;
	static VkDescriptorSetLayout set_layout      = VK_NULL_HANDLE;
	static VkDescriptorPool      pool            = VK_NULL_HANDLE;
	static VkDescriptorSet       set             = VK_NULL_HANDLE;
	static VkPipelineLayout      pipeline_layout = VK_NULL_HANDLE;
	static VkPipeline            pipeline        = VK_NULL_HANDLE;

	static void mip_barrier(VkCommandBuffer cmd, u32 base_mip, u32 mip_count,
		VkImageLayout from, VkImageLayout to, VkAccessFlags src_access, VkAccessFlags dst_access,
		VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage)
	{
		VkImageMemoryBarrier b = {};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = noise_image;
		b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, base_mip, mip_count, 0, 1 };
		b.oldLayout = from;
		b.newLayout = to;
		b.srcAccessMask = src_access;
		b.dstAccessMask = dst_access;
		vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
	}

	static VkImageView create_noise_view(u32 mip_count) {
		VkImageViewCreateInfo vci = {};
		vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vci.image = noise_image;
		vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vci.format = VK_FORMAT_R8G8B8A8_UNORM;
		vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mip_count, 0, 1 };
		VkImageView view = VK_NULL_HANDLE;
		vkCreateImageView(context().device, &vci, nullptr, &view);
		return view;
	}

	// sky_noise.comp fills mip 0, then blits the chain. the whole image stays GENERAL during the bake
	static bool bake_noise() {
		Context& c = context();

		VkImageCreateInfo ci = {};
		ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ci.imageType = VK_IMAGE_TYPE_2D;
		ci.format = VK_FORMAT_R8G8B8A8_UNORM;
		ci.extent = { NOISE_SIZE, NOISE_SIZE, 1 };
		ci.mipLevels = NOISE_MIPS;
		ci.arrayLayers = 1;
		ci.samples = VK_SAMPLE_COUNT_1_BIT;
		ci.tiling = VK_IMAGE_TILING_OPTIMAL;
		ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
			| VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo aci = {};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		if (vmaCreateImage(allocator(), &ci, &aci, &noise_image, &noise_alloc, nullptr) != VK_SUCCESS) {
			logger::fatal("Failed to create sky noise image");
			return false;
		}
		noise_view = create_noise_view(NOISE_MIPS);
		VkImageView storage_view = create_noise_view(1);

		VkDescriptorSetLayoutBinding b = {};
		b.binding = 0;
		b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		b.descriptorCount = 1;
		b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		VkDescriptorSetLayoutCreateInfo lci = {};
		lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		lci.bindingCount = 1;
		lci.pBindings = &b;
		VkDescriptorSetLayout bake_layout = VK_NULL_HANDLE;
		vkCreateDescriptorSetLayout(c.device, &lci, nullptr, &bake_layout);

		ComputePipelineSpec cspec = {};
		cspec.cs_path = "shaders/spv/sky_noise.comp.spv";
		cspec.set_layouts = &bake_layout;
		cspec.set_layout_count = 1;
		VkPipeline bake_pipeline = VK_NULL_HANDLE;
		VkPipelineLayout bake_pipeline_layout = VK_NULL_HANDLE;
		if (!create_compute_pipeline(cspec, &bake_pipeline, &bake_pipeline_layout)) {
			vkDestroyDescriptorSetLayout(c.device, bake_layout, nullptr);
			vkDestroyImageView(c.device, storage_view, nullptr);
			return false;
		}

		VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 };
		VkDescriptorPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		pci.maxSets = 1;
		pci.poolSizeCount = 1;
		pci.pPoolSizes = &ps;
		VkDescriptorPool bake_pool = VK_NULL_HANDLE;
		vkCreateDescriptorPool(c.device, &pci, nullptr, &bake_pool);

		VkDescriptorSetAllocateInfo ai = {};
		ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		ai.descriptorPool = bake_pool;
		ai.descriptorSetCount = 1;
		ai.pSetLayouts = &bake_layout;
		VkDescriptorSet bake_set = VK_NULL_HANDLE;
		vkAllocateDescriptorSets(c.device, &ai, &bake_set);

		VkDescriptorImageInfo ii = { VK_NULL_HANDLE, storage_view, VK_IMAGE_LAYOUT_GENERAL };
		VkWriteDescriptorSet w = {};
		w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w.dstSet = bake_set;
		w.dstBinding = 0;
		w.descriptorCount = 1;
		w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		w.pImageInfo = &ii;
		vkUpdateDescriptorSets(c.device, 1, &w, 0, nullptr);

		VkCommandBuffer cmd = begin_upload();
		mip_barrier(cmd, 0, NOISE_MIPS, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
			0, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);

		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bake_pipeline);
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bake_pipeline_layout, 0, 1, &bake_set, 0, nullptr);
		vkCmdDispatch(cmd, NOISE_SIZE / 8, NOISE_SIZE / 8, 1);

		for (u32 i = 1; i < NOISE_MIPS; i++) {
			mip_barrier(cmd, i - 1, 1, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
				i == 1 ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
				i == 1 ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

			i32 src = (i32)(NOISE_SIZE >> (i - 1)), dst = (i32)(NOISE_SIZE >> i);
			VkImageBlit blit = {};
			blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1 };
			blit.srcOffsets[1] = { src, src, 1 };
			blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1 };
			blit.dstOffsets[1] = { dst, dst, 1 };
			vkCmdBlitImage(cmd, noise_image, VK_IMAGE_LAYOUT_GENERAL, noise_image, VK_IMAGE_LAYOUT_GENERAL,
				1, &blit, VK_FILTER_LINEAR);
		}

		mip_barrier(cmd, 0, NOISE_MIPS, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		end_upload();
		flush_upload();  // the bake must retire before its pipeline and views are destroyed

		vkDestroyDescriptorPool(c.device, bake_pool, nullptr);
		vkDestroyPipeline(c.device, bake_pipeline, nullptr);
		vkDestroyPipelineLayout(c.device, bake_pipeline_layout, nullptr);
		vkDestroyDescriptorSetLayout(c.device, bake_layout, nullptr);
		vkDestroyImageView(c.device, storage_view, nullptr);
		return true;
	}

	static bool create_descriptors() {
		Context& c = context();

		VkSamplerCreateInfo s = {};
		s.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		s.magFilter = VK_FILTER_LINEAR;
		s.minFilter = VK_FILTER_LINEAR;
		s.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
		s.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
		s.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
		s.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
		s.maxLod = VK_LOD_CLAMP_NONE;
		if (vkCreateSampler(c.device, &s, nullptr, &sampler) != VK_SUCCESS) {
			logger::fatal("Failed to create sky sampler");
			return false;
		}

		VkDescriptorSetLayoutBinding b = {};
		b.binding = 0;
		b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		b.descriptorCount = 1;
		b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		VkDescriptorSetLayoutCreateInfo lci = {};
		lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		lci.bindingCount = 1;
		lci.pBindings = &b;
		if (vkCreateDescriptorSetLayout(c.device, &lci, nullptr, &set_layout) != VK_SUCCESS) {
			logger::fatal("Failed to create sky descriptor set layout");
			return false;
		}

		VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
		VkDescriptorPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		pci.maxSets = 1;
		pci.poolSizeCount = 1;
		pci.pPoolSizes = &ps;
		if (vkCreateDescriptorPool(c.device, &pci, nullptr, &pool) != VK_SUCCESS) {
			logger::fatal("Failed to create sky descriptor pool");
			return false;
		}

		VkDescriptorSetAllocateInfo ai = {};
		ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		ai.descriptorPool = pool;
		ai.descriptorSetCount = 1;
		ai.pSetLayouts = &set_layout;
		if (vkAllocateDescriptorSets(c.device, &ai, &set) != VK_SUCCESS) {
			logger::fatal("Failed to allocate sky descriptor set");
			return false;
		}

		VkDescriptorImageInfo ii = { sampler, noise_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		VkWriteDescriptorSet w = {};
		w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w.dstSet = set;
		w.dstBinding = 0;
		w.descriptorCount = 1;
		w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w.pImageInfo = &ii;
		vkUpdateDescriptorSets(c.device, 1, &w, 0, nullptr);
		return true;
	}

	static bool create_pipeline() {
		Targets& t = targets();
		VkFormat color_format = t.scene_hdr.format;
		VkDescriptorSetLayout layouts[] = { global_set_layout(), set_layout };

		GraphicsPipelineSpec spec = {};
		spec.vs_path = "shaders/spv/lighting.vert.spv";  // fullscreen triangle
		spec.fs_path = "shaders/spv/sky.frag.spv";
		spec.color_formats = &color_format;
		spec.color_count = 1;
		spec.depth_format = t.depth.format;
		spec.depth_test = VK_TRUE;
		spec.depth_compare = VK_COMPARE_OP_LESS_OR_EQUAL;
		spec.set_layouts = layouts;
		spec.set_layout_count = 2;
		return create_graphics_pipeline(spec, &pipeline, &pipeline_layout);
	}

	bool init_sky() {
		if (!bake_noise()) return false;
		if (!create_descriptors()) return false;
		return create_pipeline();
	}

	void shutdown_sky() {
		Context& c = context();
		if (pipeline)        vkDestroyPipeline(c.device, pipeline, nullptr);
		if (pipeline_layout) vkDestroyPipelineLayout(c.device, pipeline_layout, nullptr);
		if (pool)            vkDestroyDescriptorPool(c.device, pool, nullptr);
		if (set_layout)      vkDestroyDescriptorSetLayout(c.device, set_layout, nullptr);
		if (sampler)         vkDestroySampler(c.device, sampler, nullptr);
		if (noise_view)      vkDestroyImageView(c.device, noise_view, nullptr);
		if (noise_image)     vmaDestroyImage(allocator(), noise_image, noise_alloc);
		pipeline = VK_NULL_HANDLE;
		pipeline_layout = VK_NULL_HANDLE;
		pool = VK_NULL_HANDLE;
		set = VK_NULL_HANDLE;
		set_layout = VK_NULL_HANDLE;
		sampler = VK_NULL_HANDLE;
		noise_view = VK_NULL_HANDLE;
		noise_image = VK_NULL_HANDLE;
		noise_alloc = {};
	}

	void execute_sky_pass(VkCommandBuffer cmd) {
		Targets& t = targets();
		transition(cmd, t.scene_hdr, ResState::ColorWrite);
		transition(cmd, t.depth, ResState::DepthRead);

		VkRenderingAttachmentInfo color = {};
		color.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		color.imageView = t.scene_hdr.view;
		color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

		VkRenderingAttachmentInfo depth = {};
		depth.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		depth.imageView = t.depth.view;
		depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
		depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

		VkRenderingInfo info = {};
		info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
		info.renderArea.extent = t.extent;
		info.layerCount = 1;
		info.colorAttachmentCount = 1;
		info.pColorAttachments = &color;
		info.pDepthAttachment = &depth;
		vkCmdBeginRendering(cmd, &info);

		// lighting.vert emits z = 0; a [1,1] depth range pins the triangle to the far plane,
		// so LESS_OR_EQUAL only passes where the depth buffer is still cleared to 1
		VkViewport viewport = { 0.0f, 0.0f, (f32)t.extent.width, (f32)t.extent.height, 1.0f, 1.0f };
		vkCmdSetViewport(cmd, 0, 1, &viewport);
		VkRect2D scissor = { { 0, 0 }, t.extent };
		vkCmdSetScissor(cmd, 0, 1, &scissor);

		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
		VkDescriptorSet sets[2] = { current_global_set(), set };
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 2, sets, 0, nullptr);
		vkCmdDraw(cmd, 3, 1, 0, 0);

		vkCmdEndRendering(cmd);

		transition(cmd, t.depth, ResState::ShaderRead);
		transition(cmd, t.scene_hdr, ResState::ShaderRead);
	}

}
