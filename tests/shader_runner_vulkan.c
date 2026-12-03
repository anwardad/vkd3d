/*
 * Shader runner which uses libvkd3d-shader to compile HLSL -> D3D bytecode -> SPIR-V
 *
 * Copyright 2020-2024 Elizabeth Figura for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef _WIN32

#define COBJMACROS
#define VK_NO_PROTOTYPES
#define VKD3D_TEST_NO_DEFS
#include "config.h"
#include "vkd3d.h"
#include "vkd3d_d3dcompiler.h"
#include "shader_runner.h"
#include "vulkan_utils.h"
#include "vkd3d_test.h"

#define LOG2_E 1.44269504f
#define SQRT_LOG2_E 1.20112241f

enum shading_language
{
    D3DBC,
    DXIL,
    HLSL,
    TPF,
};

struct format_info
{
    enum DXGI_FORMAT f;
    VkFormat vk_format;
    VkImageAspectFlags vk_aspect_mask;
};

struct vulkan_resource
{
    struct resource r;

    const struct format_info *format;
    VkBuffer buffer;
    VkBufferView buffer_view;
    VkImage image;
    VkImageView image_view;
    VkDeviceMemory memory;
};

static struct vulkan_resource *vulkan_resource(struct resource *r)
{
    return CONTAINING_RECORD(r, struct vulkan_resource, r);
}

struct vulkan_shader_runner
{
    struct shader_runner r;
    enum shading_language language;
    struct shader_runner_caps caps;
    bool demote_to_helper_invocation;
    bool driver_properties;
    bool float_controls;
    bool denormal_control;

    struct vulkan_test_context context;

    ID3D10Blob *d3d_blobs[SHADER_TYPE_COUNT];
    struct vkd3d_shader_scan_signature_info signatures[SHADER_TYPE_COUNT];
    uint32_t signature_valid;
    VkExtent2D rt_size;

    struct vulkan_sampler
    {
        VkSampler vk_sampler;
        uint32_t binding;
    } samplers[MAX_SAMPLERS];

    struct
    {
        struct vkd3d_shader_compile_option *elements;
        size_t count, capacity;
    } compile_options;

    struct
    {
        struct vkd3d_shader_parameter1 *elements;
        size_t count, capacity;
    } parameters;
};

struct physical_device_info
{
    VkPhysicalDeviceFeatures2 features2;
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock_features;
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT demote_to_helper_invocation_features;

    VkPhysicalDeviceProperties2 properties2;
    VkPhysicalDeviceDriverPropertiesKHR driver_properties;
    VkPhysicalDeviceSamplerFilterMinmaxPropertiesEXT filter_minmax_properties;
    VkPhysicalDeviceFloatControlsPropertiesKHR float_controls_properties;
    VkPhysicalDeviceSubgroupProperties subgroup_properties;
};

static struct vulkan_shader_runner *vulkan_shader_runner(struct shader_runner *r)
{
    return CONTAINING_RECORD(r, struct vulkan_shader_runner, r);
}

static void vulkan_shader_runner_clear_compile_options(struct vulkan_shader_runner *runner)
{
    runner->compile_options.count = 0;
}

static void vulkan_shader_runner_add_compile_option(struct vulkan_shader_runner *runner,
        enum vkd3d_shader_compile_option_name name, unsigned int value)
{
    struct vkd3d_shader_compile_option *option;

    if (!vkd3d_array_reserve((void **)&runner->compile_options.elements, &runner->compile_options.capacity,
            runner->compile_options.count + 1, sizeof(*runner->compile_options.elements)))
        fatal_error("Failed to add compile option.\n");

    option = &runner->compile_options.elements[runner->compile_options.count++];
    option->name = name;
    option->value = value;
}

static void vulkan_shader_runner_clear_parameters(struct vulkan_shader_runner *runner)
{
    runner->parameters.count = 0;
}

static struct vkd3d_shader_parameter1 *vulkan_shader_runner_add_parameter(struct vulkan_shader_runner *runner,
        enum vkd3d_shader_parameter_name name)
{
    struct vkd3d_shader_parameter1 *p;

    if (!vkd3d_array_reserve((void **)&runner->parameters.elements, &runner->parameters.capacity,
            runner->parameters.count + 1, sizeof(*runner->parameters.elements)))
        fatal_error("Failed to add parameter.\n");

    p = &runner->parameters.elements[runner->parameters.count++];
    p->name = name;

    return p;
}

static void vulkan_shader_runner_add_parameter_imm_f32(struct vulkan_shader_runner *runner,
        enum vkd3d_shader_parameter_name name, float value)
{
    struct vkd3d_shader_parameter1 *p;

    p = vulkan_shader_runner_add_parameter(runner, name);
    p->type = VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT;
    p->data_type = VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32;
    p->u.immediate_constant.u.f32 = value;
}

static void vulkan_shader_runner_add_parameter_imm_f32v4(struct vulkan_shader_runner *runner,
        enum vkd3d_shader_parameter_name name, const struct vec4 *value)
{
    struct vkd3d_shader_parameter1 *p;

    p = vulkan_shader_runner_add_parameter(runner, name);
    p->type = VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT;
    p->data_type = VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32_VEC4;
    memcpy(p->u.immediate_constant.u.f32_vec4, value, sizeof(*value));
}

static void vulkan_shader_runner_add_parameter_imm_u32(struct vulkan_shader_runner *runner,
        enum vkd3d_shader_parameter_name name, uint32_t value)
{
    struct vkd3d_shader_parameter1 *p;

    p = vulkan_shader_runner_add_parameter(runner, name);
    p->type = VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT;
    p->data_type = VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32;
    p->u.immediate_constant.u.u32 = value;
}

static const struct format_info *get_format_info(enum DXGI_FORMAT format)
{
    size_t i;

    static const struct format_info format_info[] =
    {
#define COLOUR        (VK_IMAGE_ASPECT_COLOR_BIT)
#define DEPTH         (VK_IMAGE_ASPECT_DEPTH_BIT)
#define DEPTH_STENCIL (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
#define STENCIL       (VK_IMAGE_ASPECT_STENCIL_BIT)
        {DXGI_FORMAT_UNKNOWN,                 VK_FORMAT_UNDEFINED,           0},
        {DXGI_FORMAT_R32G32B32A32_FLOAT,      VK_FORMAT_R32G32B32A32_SFLOAT, COLOUR},
        {DXGI_FORMAT_R32G32B32A32_UINT,       VK_FORMAT_R32G32B32A32_UINT,   COLOUR},
        {DXGI_FORMAT_R32G32B32A32_SINT,       VK_FORMAT_R32G32B32A32_SINT,   COLOUR},
        {DXGI_FORMAT_R32G32B32_FLOAT,         VK_FORMAT_R32G32B32_SFLOAT,    COLOUR},
        {DXGI_FORMAT_R16G16B16A16_FLOAT,      VK_FORMAT_R16G16B16A16_SFLOAT, COLOUR},
        {DXGI_FORMAT_R16G16B16A16_UINT,       VK_FORMAT_R16G16B16A16_UINT,   COLOUR},
        {DXGI_FORMAT_R16G16B16A16_SINT,       VK_FORMAT_R16G16B16A16_SINT,   COLOUR},
        {DXGI_FORMAT_R32G32_FLOAT,            VK_FORMAT_R32G32_SFLOAT,       COLOUR},
        {DXGI_FORMAT_R32G32_UINT,             VK_FORMAT_R32G32_UINT,         COLOUR},
        {DXGI_FORMAT_R32G32_SINT,             VK_FORMAT_R32G32_SINT,         COLOUR},
        {DXGI_FORMAT_D32_FLOAT_S8X24_UINT,    VK_FORMAT_D32_SFLOAT_S8_UINT,  DEPTH_STENCIL},
        {DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT,  STENCIL},
        {DXGI_FORMAT_R8G8B8A8_UNORM,          VK_FORMAT_R8G8B8A8_UNORM,      COLOUR},
        {DXGI_FORMAT_B8G8R8A8_UNORM,          VK_FORMAT_B8G8R8A8_UNORM,      COLOUR},
        {DXGI_FORMAT_R8G8B8A8_UINT,           VK_FORMAT_R8G8B8A8_UINT,       COLOUR},
        {DXGI_FORMAT_R8G8B8A8_SINT,           VK_FORMAT_R8G8B8A8_SINT,       COLOUR},
        {DXGI_FORMAT_R32_TYPELESS,            VK_FORMAT_R32_UINT,            COLOUR},
        {DXGI_FORMAT_D32_FLOAT,               VK_FORMAT_D32_SFLOAT,          DEPTH},
        {DXGI_FORMAT_R32_FLOAT,               VK_FORMAT_R32_SFLOAT,          COLOUR},
        {DXGI_FORMAT_R32_UINT,                VK_FORMAT_R32_UINT,            COLOUR},
        {DXGI_FORMAT_R32_SINT,                VK_FORMAT_R32_SINT,            COLOUR},
        {DXGI_FORMAT_R16_FLOAT,               VK_FORMAT_R16_SFLOAT,          COLOUR},
        {DXGI_FORMAT_R16_UINT,                VK_FORMAT_R16_UINT,            COLOUR},
        {DXGI_FORMAT_R16_SINT,                VK_FORMAT_R16_SINT,            COLOUR},
        {DXGI_FORMAT_R8_UNORM,                VK_FORMAT_R8_UNORM,            COLOUR},
        {DXGI_FORMAT_R8_UINT,                 VK_FORMAT_R8_UINT,             COLOUR},
        {DXGI_FORMAT_R8_SINT,                 VK_FORMAT_R8_SINT,             COLOUR},
#undef STENCIL
#undef DEPTH_STENCIL
#undef DEPTH
#undef COLOUR
    };

    for (i = 0; i < ARRAY_SIZE(format_info); ++i)
    {
        if (format_info[i].f == format)
            return &format_info[i];
    }

    fatal_error("Failed to find format info for format %#x.\n", format);
}

static VkComponentSwizzle vk_component_swizzle_from_d3d12(unsigned int d3d12_swizzle)
{
    switch (d3d12_swizzle)
    {
        case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0: return VK_COMPONENT_SWIZZLE_R;
        case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1: return VK_COMPONENT_SWIZZLE_G;
        case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2: return VK_COMPONENT_SWIZZLE_B;
        case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3: return VK_COMPONENT_SWIZZLE_A;
        case D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0: return VK_COMPONENT_SWIZZLE_ZERO;
        case D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1: return VK_COMPONENT_SWIZZLE_ONE;

        default:
            fatal_error("Unhandled shader component mapping %#x.\n", d3d12_swizzle);
    }
}

static VkComponentMapping vk_component_mapping_from_d3d12(unsigned int d3d12_swizzle)
{
    return (VkComponentMapping)
    {
        vk_component_swizzle_from_d3d12(D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(0, d3d12_swizzle)),
        vk_component_swizzle_from_d3d12(D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(1, d3d12_swizzle)),
        vk_component_swizzle_from_d3d12(D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(2, d3d12_swizzle)),
        vk_component_swizzle_from_d3d12(D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(3, d3d12_swizzle)),
    };
}

static void resource_init_texture(struct vulkan_shader_runner *runner, struct vulkan_resource *resource,
        const struct resource_params *params)
{
    VkImageUsageFlagBits usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const struct vulkan_test_context *context = &runner->context;
    const struct format_info *format = resource->format;
    const struct resource_desc *desc = &params->desc;
    uint32_t layer_count = desc->layer_count;
    VkImageAspectFlags vk_aspect_mask;
    VkDevice device = context->device;
    unsigned int buffer_offset = 0;
    VkComponentMapping components;
    VkDeviceMemory staging_memory;
    VkImageCreateFlags flags = 0;
    VkBuffer staging_buffer;
    VkImageType image_type;
    float min_lod_clamp;
    void *data;

    vk_aspect_mask = format->vk_aspect_mask;

    if (params->desc.type == RESOURCE_TYPE_UAV)
    {
        layout = VK_IMAGE_LAYOUT_GENERAL;
        usage |= VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    else if (vk_aspect_mask == VK_IMAGE_ASPECT_STENCIL_BIT)
    {
        components = (VkComponentMapping)
        {
            VK_COMPONENT_SWIZZLE_ZERO,
            VK_COMPONENT_SWIZZLE_R,
            VK_COMPONENT_SWIZZLE_ZERO,
            VK_COMPONENT_SWIZZLE_ZERO,
        };
    }
    else
    {
        components = vk_component_mapping_from_d3d12(resource->r.desc.swizzle);
    }

    if (params->desc.dimension == RESOURCE_DIMENSION_3D)
        image_type = VK_IMAGE_TYPE_3D;
    else
        image_type = VK_IMAGE_TYPE_2D;

    if (params->desc.dimension == RESOURCE_DIMENSION_CUBE)
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;

    min_lod_clamp = runner->caps.shader_caps[SHADER_CAP_MIN_LOD_CLAMP] ? desc->min_lod_clamp : 0.0f;

    resource->image = create_vulkan_image(context, image_type, desc->width,
            desc->height, desc->depth, desc->level_count, desc->layer_count,
            desc->sample_count, usage, format->vk_format, flags, &resource->memory);
    resource->image_view = create_vulkan_image_view(context, resource->image, format->vk_format, vk_aspect_mask,
            image_type, (params->desc.dimension == RESOURCE_DIMENSION_CUBE), layer_count, min_lod_clamp,
            params->desc.type == RESOURCE_TYPE_UAV ? NULL : &components);

    if (!params->data)
    {
        begin_command_buffer(context);
        transition_image_layout(context, resource->image, vk_aspect_mask,
                0, layer_count, VK_IMAGE_LAYOUT_UNDEFINED, layout);
        end_command_buffer(context);
        return;
    }

    staging_buffer = create_vulkan_buffer(context, params->data_size,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &staging_memory);
    VK_CALL(vkMapMemory(device, staging_memory, 0, VK_WHOLE_SIZE, 0, &data));
    memcpy(data, params->data, params->data_size);
    VK_CALL(vkUnmapMemory(device, staging_memory));

    begin_command_buffer(context);

    transition_image_layout(context, resource->image, vk_aspect_mask, 0, layer_count,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    for (unsigned int level = 0; level < params->desc.level_count; ++level)
    {
        unsigned int level_width = get_level_dimension(params->desc.width, level);
        unsigned int level_height = get_level_dimension(params->desc.height, level);
        unsigned int level_depth = get_level_dimension(params->desc.depth, level);

        for (unsigned int layer = 0; layer < params->desc.layer_count; ++layer)
        {
            VkBufferImageCopy region = {0};

            region.bufferOffset = buffer_offset;
            region.imageSubresource.mipLevel = level;
            region.imageSubresource.aspectMask = vk_aspect_mask;
            region.imageSubresource.baseArrayLayer = layer;
            region.imageSubresource.layerCount = 1;
            region.imageExtent.width = level_width;
            region.imageExtent.height = level_height;
            region.imageExtent.depth = level_depth;
            VK_CALL(vkCmdCopyBufferToImage(context->cmd_buffer, staging_buffer, resource->image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region));

            buffer_offset += level_depth * level_width * level_height * params->desc.texel_size;
        }
    }

    transition_image_layout(context, resource->image, vk_aspect_mask, 0,
            layer_count, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, layout);

    end_command_buffer(context);

    VK_CALL(vkFreeMemory(device, staging_memory, NULL));
    VK_CALL(vkDestroyBuffer(device, staging_buffer, NULL));
}

static void resource_init_buffer(struct vulkan_shader_runner *runner, struct vulkan_resource *resource,
        const struct resource_params *params)
{
    const struct vulkan_test_context *context = &runner->context;
    VkFormat format = resource->format->vk_format;
    VkDevice device = context->device;
    VkBufferUsageFlagBits usage;
    void *data;

    if (params->desc.type == RESOURCE_TYPE_UAV)
        usage = VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    else
        usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;

    /* d3d12 requires DXGI_FORMAT_UNKNOWN for structured buffers, but Vulkan requires a defined format. */
    if (format == VK_FORMAT_UNDEFINED && params->stride)
        format = VK_FORMAT_R32_UINT;

    resource->buffer = create_vulkan_buffer(context, params->desc.width * params->desc.texel_size, usage,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &resource->memory);
    resource->buffer_view = create_vulkan_buffer_view(context, resource->buffer, format, 0);

    if (!params->data)
        return;

    VK_CALL(vkMapMemory(device, resource->memory, 0, VK_WHOLE_SIZE, 0, &data));
    memcpy(data, params->data, params->data_size);
    VK_CALL(vkUnmapMemory(device, resource->memory));
}

static struct resource *vulkan_runner_create_resource(struct shader_runner *r, const struct resource_params *params)
{
    struct vulkan_shader_runner *runner = vulkan_shader_runner(r);
    const struct vulkan_test_context *context = &runner->context;
    const struct resource_desc *desc = &params->desc;
    unsigned int layer_count = desc->layer_count;
    VkDevice device = context->device;
    const struct format_info *format;
    struct vulkan_resource *resource;
    void *data;

    resource = calloc(1, sizeof(*resource));
    init_resource(&resource->r, params);
    format = resource->format = get_format_info(params->desc.format);

    switch (params->desc.type)
    {
        case RESOURCE_TYPE_RENDER_TARGET:
            resource->image = create_vulkan_image(context, VK_IMAGE_TYPE_2D,
                    desc->width, desc->height, 1, desc->level_count, desc->layer_count, desc->sample_count,
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                    format->vk_format, 0, &resource->memory);
            resource->image_view = create_vulkan_image_view(context, resource->image, format->vk_format,
                    format->vk_aspect_mask, VK_IMAGE_TYPE_2D, false, layer_count, 0.0f, NULL);

            begin_command_buffer(context);
            transition_image_layout(context, resource->image, format->vk_aspect_mask, 0, layer_count,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            end_command_buffer(context);
            break;

        case RESOURCE_TYPE_DEPTH_STENCIL:
            resource->image = create_vulkan_image(context, VK_IMAGE_TYPE_2D,
                    desc->width, desc->height, 1, desc->level_count, desc->layer_count, desc->sample_count,
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    format->vk_format, 0, &resource->memory);
            resource->image_view = create_vulkan_image_view(context, resource->image, format->vk_format,
                    format->vk_aspect_mask, VK_IMAGE_TYPE_2D, false, layer_count, 0.0f, NULL);

            begin_command_buffer(context);
            transition_image_layout(context, resource->image, format->vk_aspect_mask, 0, layer_count,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            end_command_buffer(context);
            break;

        case RESOURCE_TYPE_TEXTURE:
        case RESOURCE_TYPE_UAV:
            if (params->desc.dimension == RESOURCE_DIMENSION_BUFFER)
                resource_init_buffer(runner, resource, params);
            else
                resource_init_texture(runner, resource, params);
            break;

        case RESOURCE_TYPE_VERTEX_BUFFER:
            resource->buffer = create_vulkan_buffer(context, params->desc.width * params->desc.texel_size,
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &resource->memory);

            VK_CALL(vkMapMemory(device, resource->memory, 0, VK_WHOLE_SIZE, 0, &data));
            memcpy(data, params->data, params->data_size);
            VK_CALL(vkUnmapMemory(device, resource->memory));
            break;

        case RESOURCE_TYPE_UNIFORM_BUFFER:
            fatal_error("Uniform buffer resource creation not implemented.\n");
    }

    return &resource->r;
}

static void vulkan_runner_destroy_resource(struct shader_runner *r, struct resource *res)
{
    struct vulkan_shader_runner *runner = vulkan_shader_runner(r);
    const struct vulkan_test_context *context = &runner->context;
    struct vulkan_resource *resource = vulkan_resource(res);
    VkDevice device = context->device;

    if (resource->memory)
        VK_CALL(vkFreeMemory(device, resource->memory, NULL));
    if (resource->image)
        VK_CALL(vkDestroyImage(device, resource->image, NULL));
    if (resource->image_view)
        VK_CALL(vkDestroyImageView(device, resource->image_view, NULL));
    if (resource->buffer)
        VK_CALL(vkDestroyBuffer(device, resource->buffer, NULL));
    if (resource->buffer_view)
        VK_CALL(vkDestroyBufferView(device, resource->buffer_view, NULL));

    free(resource);
}

static struct vulkan_resource *find_resource(struct vulkan_shader_runner *runner,
        const struct descriptor_mapping *descriptor, unsigned int offset)
{
    enum resource_type resource_type;
    struct resource *resource;

    switch (descriptor->type)
    {
        case VKD3D_SHADER_DESCRIPTOR_TYPE_SRV:
            resource_type = RESOURCE_TYPE_TEXTURE;
            break;

        case VKD3D_SHADER_DESCRIPTOR_TYPE_UAV:
            resource_type = RESOURCE_TYPE_UAV;
            break;

        default:
            fatal_error("Unhandled descriptor type %#x.\n", descriptor->type);
    }

    if (!(resource = shader_runner_get_resource(&runner->r, resource_type, descriptor->target_idx + offset)))
        return NULL;

    return vulkan_resource(resource);
}

static bool is_mapping_buffer(struct vulkan_shader_runner *runner, const struct descriptor_mapping *descriptor)
{
    bool is_buffer = false, found = false;
    unsigned int i;

    for (i = 0; i < descriptor->count; ++i)
    {
        const struct vulkan_resource *resource;

        if (!(resource = find_resource(runner, descriptor, i)))
            continue;

        if (!found)
        {
            is_buffer = resource->r.desc.dimension == RESOURCE_DIMENSION_BUFFER;
            found = true;
            continue;
        }

        if (is_buffer != (resource->r.desc.dimension == RESOURCE_DIMENSION_BUFFER))
            fatal_error("Descriptor binding with mixed buffer and non-buffer resources.\n");
    }

    /* It might be that we found no descriptor at all; in that case it doesn't
     * matter what we return. */
    return is_buffer;
}

static enum vkd3d_shader_fog_fragment_mode get_fog_fragment_mode(enum fog_mode mode)
{
    switch (mode)
    {
        case FOG_MODE_DISABLE: return VKD3D_SHADER_FOG_FRAGMENT_NONE;
        case FOG_MODE_NONE: return VKD3D_SHADER_FOG_FRAGMENT_LINEAR;
        case FOG_MODE_LINEAR: return VKD3D_SHADER_FOG_FRAGMENT_LINEAR;
        case FOG_MODE_EXP: return VKD3D_SHADER_FOG_FRAGMENT_EXP;
        case FOG_MODE_EXP2: return VKD3D_SHADER_FOG_FRAGMENT_EXP2;
        default: fatal_error("Unhandled fog mode %#x.\n", mode);
    }
}

static enum vkd3d_shader_fog_source get_fog_source(const struct shader_runner *runner)
{
    if (runner->fog_mode == FOG_MODE_DISABLE)
        return VKD3D_SHADER_FOG_SOURCE_FOG;
    else if (runner->fog_mode == FOG_MODE_NONE)
        return VKD3D_SHADER_FOG_SOURCE_FOG_OR_SPECULAR_W;

    return runner->ortho_fog ? VKD3D_SHADER_FOG_SOURCE_Z : VKD3D_SHADER_FOG_SOURCE_W;
}

static void free_d3d_blobs(struct vulkan_shader_runner *runner)
{
    unsigned int i;

    for (i = 0; i < SHADER_TYPE_COUNT; ++i)
    {
        if (runner->signature_valid & (1u << i))
            vkd3d_shader_free_scan_signature_info(&runner->signatures[i]);

        if (runner->d3d_blobs[i])
        {
            ID3D10Blob_Release(runner->d3d_blobs[i]);
            runner->d3d_blobs[i] = NULL;
        }
    }

    runner->signature_valid = 0;
}

static unsigned int get_matrix_pack_order(unsigned int options)
{
    if (options & D3DCOMPILE_PACK_MATRIX_ROW_MAJOR)
        return VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ROW_MAJOR;
    if (options & D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR)
        return VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_COLUMN_MAJOR;
    return 0;
}

static unsigned int get_backward_compatibility(unsigned int options)
{
    if (options & D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY)
        return VKD3D_SHADER_COMPILE_OPTION_BACKCOMPAT_MAP_SEMANTIC_NAMES
                | VKD3D_SHADER_COMPILE_OPTION_BACKCOMPAT_ALLOW_HALF_GLOBALS;
    return VKD3D_SHADER_COMPILE_OPTION_CONST_GLOBAL_UNIFORMS;
}

static unsigned int get_ieee_754_fp(unsigned int options)
{
    if (options & D3DCOMPILE_IEEE_STRICTNESS)
        return 1;
    return 0;
}

static void init_compile_options(struct vulkan_shader_runner *runner)
{
    vulkan_shader_runner_clear_compile_options(runner);
    vulkan_shader_runner_add_compile_option(runner,
            VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_CURRENT);
    vulkan_shader_runner_add_compile_option(runner,
            VKD3D_SHADER_COMPILE_OPTION_FEATURE, shader_runner_caps_get_feature_flags(&runner->caps));
    vulkan_shader_runner_add_compile_option(runner,
            VKD3D_SHADER_COMPILE_OPTION_TYPED_UAV, shader_runner_caps_get_typed_uav_compile_option(&runner->caps));
    vulkan_shader_runner_add_compile_option(runner, VKD3D_SHADER_COMPILE_OPTION_GLOBAL_FLAGS0_OVERRIDE_MASK,
            shader_runner_get_global_flags0_override_compile_option(&runner->r, true));
    vulkan_shader_runner_add_compile_option(runner, VKD3D_SHADER_COMPILE_OPTION_GLOBAL_FLAGS0_OVERRIDE_VALUE,
            shader_runner_get_global_flags0_override_compile_option(&runner->r, false));
    if (!runner->denormal_control)
    {
        vulkan_shader_runner_add_compile_option(runner,
                VKD3D_SHADER_COMPILE_OPTION_DENORMAL_MODE_F16, VKD3D_SHADER_DENORMAL_MODE_ANY);
        vulkan_shader_runner_add_compile_option(runner,
                VKD3D_SHADER_COMPILE_OPTION_DENORMAL_MODE_F32, VKD3D_SHADER_DENORMAL_MODE_ANY);
        vulkan_shader_runner_add_compile_option(runner,
                VKD3D_SHADER_COMPILE_OPTION_DENORMAL_MODE_F64, VKD3D_SHADER_DENORMAL_MODE_ANY);
    }
    vulkan_shader_runner_add_compile_option(runner,
            VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ORDER, get_matrix_pack_order(runner->r.compile_options));
    vulkan_shader_runner_add_compile_option(runner,
            VKD3D_SHADER_COMPILE_OPTION_BACKWARD_COMPATIBILITY, get_backward_compatibility(runner->r.compile_options));
    vulkan_shader_runner_add_compile_option(runner,
            VKD3D_SHADER_COMPILE_OPTION_IEEE_754_FP, get_ieee_754_fp(runner->r.compile_options));
}

static void init_parameters(struct vulkan_shader_runner *runner)
{
    unsigned int i;

    vulkan_shader_runner_clear_parameters(runner);

    vulkan_shader_runner_add_parameter_imm_u32(runner,
            VKD3D_SHADER_PARAMETER_NAME_RASTERIZER_SAMPLE_COUNT, runner->r.sample_count);
    vulkan_shader_runner_add_parameter_imm_u32(runner,
            VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_FUNC, runner->r.alpha_test_func);
    vulkan_shader_runner_add_parameter_imm_f32(runner,
            VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_REF, runner->r.alpha_test_ref);
    vulkan_shader_runner_add_parameter_imm_u32(runner,
            VKD3D_SHADER_PARAMETER_NAME_FLAT_INTERPOLATION, runner->r.flat_shading);
    vulkan_shader_runner_add_parameter_imm_u32(runner,
            VKD3D_SHADER_PARAMETER_NAME_CLIP_PLANE_MASK, runner->r.clip_plane_mask);

    for (i = 0; i < 8; ++i)
    {
        vulkan_shader_runner_add_parameter_imm_f32v4(runner,
                VKD3D_SHADER_PARAMETER_NAME_CLIP_PLANE_0 + i, &runner->r.clip_planes[i]);
    }

    vulkan_shader_runner_add_parameter_imm_f32(runner, VKD3D_SHADER_PARAMETER_NAME_POINT_SIZE, runner->r.point_size);
    vulkan_shader_runner_add_parameter_imm_f32(runner,
            VKD3D_SHADER_PARAMETER_NAME_POINT_SIZE_MIN, runner->r.point_size_min);
    vulkan_shader_runner_add_parameter_imm_f32(runner,
            VKD3D_SHADER_PARAMETER_NAME_POINT_SIZE_MAX, runner->r.point_size_max);
    vulkan_shader_runner_add_parameter_imm_u32(runner,
            VKD3D_SHADER_PARAMETER_NAME_POINT_SPRITE, runner->r.point_sprite);
    vulkan_shader_runner_add_parameter_imm_f32v4(runner,
            VKD3D_SHADER_PARAMETER_NAME_FOG_COLOUR, &runner->r.fog_colour);
    vulkan_shader_runner_add_parameter_imm_u32(runner,
            VKD3D_SHADER_PARAMETER_NAME_FOG_FRAGMENT_MODE, get_fog_fragment_mode(runner->r.fog_mode));

    switch (runner->r.fog_mode)
    {
        case FOG_MODE_NONE:
            vulkan_shader_runner_add_parameter_imm_f32(runner, VKD3D_SHADER_PARAMETER_NAME_FOG_END, 0.0f);
            vulkan_shader_runner_add_parameter_imm_f32(runner, VKD3D_SHADER_PARAMETER_NAME_FOG_SCALE, -1.0f);
            break;

        case FOG_MODE_LINEAR:
            vulkan_shader_runner_add_parameter_imm_f32(runner, VKD3D_SHADER_PARAMETER_NAME_FOG_END, runner->r.fog_end);
            vulkan_shader_runner_add_parameter_imm_f32(runner, VKD3D_SHADER_PARAMETER_NAME_FOG_SCALE,
                    1.0 / (runner->r.fog_end - runner->r.fog_start));
            break;

        case FOG_MODE_EXP:
            vulkan_shader_runner_add_parameter_imm_f32(runner,
                    VKD3D_SHADER_PARAMETER_NAME_FOG_SCALE, runner->r.fog_density * LOG2_E);
            break;

        case FOG_MODE_EXP2:
            vulkan_shader_runner_add_parameter_imm_f32(runner,
                    VKD3D_SHADER_PARAMETER_NAME_FOG_SCALE, runner->r.fog_density * SQRT_LOG2_E);
            break;

        case FOG_MODE_DISABLE:
            break;
    }

    vulkan_shader_runner_add_parameter_imm_u32(runner,
            VKD3D_SHADER_PARAMETER_NAME_FOG_SOURCE, get_fog_source(&runner->r));

    for (i = 0; i < 6; ++i)
    {
        vulkan_shader_runner_add_parameter_imm_f32v4(runner,
                VKD3D_SHADER_PARAMETER_NAME_BUMP_MATRIX_0 + i, (struct vec4 *)runner->r.bump[i].matrix);
        vulkan_shader_runner_add_parameter_imm_f32(runner,
                VKD3D_SHADER_PARAMETER_NAME_BUMP_LUMINANCE_SCALE_0 + i, runner->r.bump[i].luminance_scale);
        vulkan_shader_runner_add_parameter_imm_f32(runner,
                VKD3D_SHADER_PARAMETER_NAME_BUMP_LUMINANCE_OFFSET_0 + i, runner->r.bump[i].luminance_offset);
    }

    vulkan_shader_runner_add_parameter_imm_u32(runner,
            VKD3D_SHADER_PARAMETER_NAME_PROJECTED_TEXTURE_MASK, runner->r.projected_texture_mask);
}

static bool compile_shader(struct vulkan_shader_runner *runner,
        enum shader_type type, struct vkd3d_shader_code *spirv)
{
    struct vkd3d_shader_d3dbc_source_info d3dbc_source_info = {.type = VKD3D_SHADER_STRUCTURE_TYPE_D3DBC_SOURCE_INFO};
    struct vkd3d_shader_varying_map_info varying_map_info = {.type = VKD3D_SHADER_STRUCTURE_TYPE_VARYING_MAP_INFO};
    struct vkd3d_shader_spirv_target_info spirv_info = {.type = VKD3D_SHADER_STRUCTURE_TYPE_SPIRV_TARGET_INFO};
    struct vkd3d_shader_interface_info interface_info = {.type = VKD3D_SHADER_STRUCTURE_TYPE_INTERFACE_INFO};
    struct vkd3d_shader_parameter_info parameter_info = {.type = VKD3D_SHADER_STRUCTURE_TYPE_PARAMETER_INFO};
    struct vkd3d_shader_hlsl_source_info hlsl_info = {.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO};
    struct vkd3d_shader_compile_info info = {.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    struct vkd3d_shader_push_constant_buffer push_constants[MAX_UNIFORM_BUFFERS];
    struct vkd3d_shader_resource_binding bindings[MAX_RESOURCES + MAX_SAMPLERS];
    enum vkd3d_shader_spirv_extension spirv_extensions[5];
    struct vkd3d_shader_varying_map varying_map[12];
    struct vkd3d_shader_resource_binding *binding;
    uint32_t offset, size;
    char profile[7];
    unsigned int i;
    char *messages;
    int ret;

    info.next = &spirv_info;
    if (runner->language == HLSL && runner->r.shader_format[type] == SOURCE_FORMAT_HLSL)
    {
        hlsl_info.next = info.next;
        sprintf(profile, "%s_%s", shader_type_string(type), shader_model_string(runner->r.shader_model));
        hlsl_info.profile = profile;

        info.next = &hlsl_info;
        info.source.code = runner->r.shader_source[type];
        info.source.size = strlen(info.source.code);
        info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    }
    else
    {
        /* If we're not compiling HLSL directly to SPIR-V, we need to compile
         * to d3dbc/TPF/DXIL first. */
        if (!(runner->d3d_blobs[type] = compile_hlsl(&runner->r, type)))
            return false;
        info.source.code = ID3D10Blob_GetBufferPointer(runner->d3d_blobs[type]);
        info.source.size = ID3D10Blob_GetBufferSize(runner->d3d_blobs[type]);
        if (runner->r.shader_model < SHADER_MODEL_4_0)
            info.source_type = VKD3D_SHADER_SOURCE_D3D_BYTECODE;
        else if (runner->r.shader_model < SHADER_MODEL_6_0)
            info.source_type = VKD3D_SHADER_SOURCE_DXBC_TPF;
        else
            info.source_type = VKD3D_SHADER_SOURCE_DXBC_DXIL;
    }
    info.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
    info.options = runner->compile_options.elements;
    info.option_count = runner->compile_options.count;
    info.log_level = VKD3D_SHADER_LOG_WARNING;

    if (type == SHADER_TYPE_PS && info.source_type == VKD3D_SHADER_SOURCE_D3D_BYTECODE)
    {
        d3dbc_source_info.next = info.next;
        info.next = &d3dbc_source_info;

        for (i = 0; i < runner->r.resource_count; ++i)
        {
            const struct resource *resource = runner->r.resources[i];

            if (resource->desc.type != RESOURCE_TYPE_TEXTURE
                    || resource->desc.slot > ARRAY_SIZE(d3dbc_source_info.texture_dimensions))
                continue;

            if (resource->desc.dimension == RESOURCE_DIMENSION_3D)
                d3dbc_source_info.texture_dimensions[resource->desc.slot] = VKD3D_SHADER_RESOURCE_TEXTURE_3D;
            else if (resource->desc.dimension == RESOURCE_DIMENSION_CUBE)
                d3dbc_source_info.texture_dimensions[resource->desc.slot] = VKD3D_SHADER_RESOURCE_TEXTURE_CUBE;
            else
                d3dbc_source_info.texture_dimensions[resource->desc.slot] = VKD3D_SHADER_RESOURCE_TEXTURE_2D;
        }
    }

    spirv_info.next = &interface_info;
    if (runner->context.vk_api_version >= VK_API_VERSION_1_1)
        spirv_info.environment = VKD3D_SHADER_SPIRV_ENVIRONMENT_VULKAN_1_1;
    else
        spirv_info.environment = VKD3D_SHADER_SPIRV_ENVIRONMENT_VULKAN_1_0;
    spirv_info.extensions = spirv_extensions;
    spirv_info.extension_count = 0;

    if (runner->caps.shader_caps[SHADER_CAP_NO_REFACTORING])
        spirv_extensions[spirv_info.extension_count++] = VKD3D_SHADER_SPIRV_EXTENSION_KHR_FLOAT_CONTROLS;
    if (runner->caps.shader_caps[SHADER_CAP_ROV])
        spirv_extensions[spirv_info.extension_count++] = VKD3D_SHADER_SPIRV_EXTENSION_EXT_FRAGMENT_SHADER_INTERLOCK;
    if (runner->caps.shader_caps[SHADER_CAP_RT_VP_ARRAY_INDEX])
        spirv_extensions[spirv_info.extension_count++] = VKD3D_SHADER_SPIRV_EXTENSION_EXT_VIEWPORT_INDEX_LAYER;
    if (runner->caps.shader_caps[SHADER_CAP_STENCIL_EXPORT])
        spirv_extensions[spirv_info.extension_count++] = VKD3D_SHADER_SPIRV_EXTENSION_EXT_STENCIL_EXPORT;
    if (runner->demote_to_helper_invocation)
        spirv_extensions[spirv_info.extension_count++] = VKD3D_SHADER_SPIRV_EXTENSION_EXT_DEMOTE_TO_HELPER_INVOCATION;

    for (i = 0, offset = 0; i < ARRAY_SIZE(runner->r.uniform_buffers); ++i)
    {
        struct vkd3d_shader_push_constant_buffer *p = &push_constants[i];
        const struct uniform_buffer *u = &runner->r.uniform_buffers[i];

        size = u->count * sizeof(*u->elements);
        p->register_space = 0;
        p->register_index = i;
        p->shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
        p->offset = offset;
        p->size = size;
        offset += size;
    }

    for (i = 0; i < runner->r.descriptor_count; ++i)
    {
        const struct descriptor_mapping *mapping = &runner->r.descriptors[i];

        binding = &bindings[interface_info.binding_count++];
        binding->type = mapping->type;
        binding->register_space = mapping->register_space;
        binding->register_index = mapping->register_idx;
        binding->shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
        binding->flags = is_mapping_buffer(runner, mapping) ?
                VKD3D_SHADER_BINDING_FLAG_BUFFER : VKD3D_SHADER_BINDING_FLAG_IMAGE;
        binding->binding.set = 0;
        binding->binding.binding = i;
        binding->binding.count = mapping->count;
    }

    for (i = 0; i < runner->r.sampler_count; ++i)
    {
        binding = &bindings[interface_info.binding_count++];
        binding->type = VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER;
        binding->register_space = 0;
        binding->register_index = runner->r.samplers[i].slot;
        binding->shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
        binding->flags = 0;
        binding->binding.set = 0;
        binding->binding.binding = runner->samplers[i].binding;
        binding->binding.count = 1;
    }

    interface_info.next = &parameter_info;
    interface_info.bindings = bindings;

    interface_info.push_constant_buffer_count = ARRAY_SIZE(push_constants);
    interface_info.push_constant_buffers = push_constants;

    parameter_info.parameters = runner->parameters.elements;
    parameter_info.parameter_count = runner->parameters.count;

    runner->signatures[type].next = info.next;
    runner->signatures[type].type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_SIGNATURE_INFO;
    info.next = &runner->signatures[type];

    /* For d3dbc shaders we need the vertex shader output signature to build
     * the varying map. */
    if (type == SHADER_TYPE_VS && runner->r.shader_model < SHADER_MODEL_4_0)
    {
        /* If fragment shader compilation failed, we won't have its input
         * signature here either. */
        if (!(runner->signature_valid & (1u << SHADER_TYPE_PS)) || (ret = vkd3d_shader_scan(&info, NULL)) < 0)
            return false;
        runner->signature_valid |= (1u << type);

        varying_map_info.next = runner->signatures[type].next;
        varying_map_info.varying_map = varying_map;
        info.next = &varying_map_info;

        vkd3d_shader_build_varying_map(&runner->signatures[SHADER_TYPE_VS].output,
                &runner->signatures[SHADER_TYPE_PS].input, &varying_map_info.varying_count, varying_map);
        ok(varying_map_info.varying_count <= ARRAY_SIZE(varying_map),
                "Got unexpected count %u.\n", varying_map_info.varying_count);
    }

    ret = vkd3d_shader_compile(&info, spirv, &messages);
    if (messages && vkd3d_test_state.debug_level)
        trace("%s\n", messages);
    vkd3d_shader_free_messages(messages);
    if (ret)
    {
        if (runner->signature_valid & (1u << type))
        {
            vkd3d_shader_free_scan_signature_info(&runner->signatures[type]);
            runner->signature_valid &= ~(1u << type);
        }
        return false;
    }
    runner->signature_valid |= (1u << type);

    return true;
}

static bool create_shader_stage(struct vulkan_shader_runner *runner,
        VkPipelineShaderStageCreateInfo *stage_info, enum shader_type type, enum VkShaderStageFlagBits stage)
{
    VkShaderModuleCreateInfo module_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    const struct vulkan_test_context *context = &runner->context;
    struct vkd3d_shader_code spirv;

    if (!compile_shader(runner, type, &spirv))
        return false;

    memset(stage_info, 0, sizeof(*stage_info));
    stage_info->sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stage_info->stage = stage;
    stage_info->pName = "main";

    module_info.codeSize = spirv.size;
    module_info.pCode = spirv.code;

    VK_CALL(vkCreateShaderModule(context->device, &module_info, NULL, &stage_info->module));
    vkd3d_shader_free_shader_code(&spirv);
    return true;
}

static VkPrimitiveTopology vulkan_primitive_topology_from_d3d(D3D_PRIMITIVE_TOPOLOGY topology)
{
    switch (topology)
    {
        default:
            if (topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST
                    && topology <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)
                return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
            fatal_error("Unhandled primitive topology %#x.\n", topology);
            /* fall through */
        case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
            return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    }
}

static VkPipelineLayout create_pipeline_layout(const struct vulkan_shader_runner *runner,
        VkDescriptorSetLayout set_layout)
{
    VkPipelineLayoutCreateInfo layout_desc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    const struct vulkan_test_context *context = &runner->context;
    VkPushConstantRange push_constant_range;
    VkPipelineLayout pipeline_layout;
    size_t size, i;

    layout_desc.setLayoutCount = 1;
    layout_desc.pSetLayouts = &set_layout;

    for (i = 0, size = 0; i < ARRAY_SIZE(runner->r.uniform_buffers); ++i)
    {
        const struct uniform_buffer *u = &runner->r.uniform_buffers[i];

        size += u->count * sizeof(*u->elements);
    }

    if (size)
    {
        layout_desc.pushConstantRangeCount = 1;
        layout_desc.pPushConstantRanges = &push_constant_range;

        push_constant_range.stageFlags = VK_SHADER_STAGE_ALL;
        push_constant_range.offset = 0;
        push_constant_range.size = size;
    }

    VK_CALL(vkCreatePipelineLayout(context->device, &layout_desc, NULL, &pipeline_layout));

    return pipeline_layout;
}

static enum VkCompareOp vk_compare_op_from_d3d12(D3D12_COMPARISON_FUNC op)
{
    switch (op)
    {
        case D3D12_COMPARISON_FUNC_NEVER:
            return VK_COMPARE_OP_NEVER;
        case D3D12_COMPARISON_FUNC_LESS:
            return VK_COMPARE_OP_LESS;
        case D3D12_COMPARISON_FUNC_EQUAL:
            return VK_COMPARE_OP_EQUAL;
        case D3D12_COMPARISON_FUNC_LESS_EQUAL:
            return VK_COMPARE_OP_LESS_OR_EQUAL;
        case D3D12_COMPARISON_FUNC_GREATER:
            return VK_COMPARE_OP_GREATER;
        case D3D12_COMPARISON_FUNC_NOT_EQUAL:
            return VK_COMPARE_OP_NOT_EQUAL;
        case D3D12_COMPARISON_FUNC_GREATER_EQUAL:
            return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case D3D12_COMPARISON_FUNC_ALWAYS:
            return VK_COMPARE_OP_ALWAYS;
        default:
            fatal_error("Unhandled compare op %#x.\n", op);
    }
}

static enum VkStencilOp vk_stencil_op_from_d3d12(D3D12_STENCIL_OP op)
{
    switch (op)
    {
        case D3D12_STENCIL_OP_KEEP:
            return VK_STENCIL_OP_KEEP;
        case D3D12_STENCIL_OP_ZERO:
            return VK_STENCIL_OP_ZERO;
        case D3D12_STENCIL_OP_REPLACE:
            return VK_STENCIL_OP_REPLACE;
        case D3D12_STENCIL_OP_INCR_SAT:
            return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case D3D12_STENCIL_OP_DECR_SAT:
            return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case D3D12_STENCIL_OP_INVERT:
            return VK_STENCIL_OP_INVERT;
        case D3D12_STENCIL_OP_INCR:
            return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case D3D12_STENCIL_OP_DECR:
            return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default:
            fatal_error("Unhandled stencil op %#x.\n", op);
    }
}

static VkPipeline create_graphics_pipeline(struct vulkan_shader_runner *runner, VkRenderPass render_pass,
        VkPipelineLayout pipeline_layout, D3D_PRIMITIVE_TOPOLOGY primitive_topology)
{
    VkPipelineInputAssemblyStateCreateInfo ia_desc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs_desc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineVertexInputStateCreateInfo input_desc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineColorBlendStateCreateInfo blend_desc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms_desc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vp_desc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pipeline_desc = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkViewport viewports[ARRAY_SIZE(runner->r.viewports)] = {{.y = runner->rt_size.height,
            .width = runner->rt_size.width, .height = -(float)runner->rt_size.height, .maxDepth = 1}};
    VkRect2D scissor_rects[ARRAY_SIZE(runner->r.viewports)] = {{.extent = runner->rt_size}};
    VkPipelineColorBlendAttachmentState attachment_desc[MAX_RESOURCES] = {0};
    VkVertexInputBindingDescription input_bindings[MAX_INPUT_BINDINGS];
    const struct vulkan_test_context *context = &runner->context;
    VkPipelineTessellationStateCreateInfo tessellation_info;
    VkVertexInputAttributeDescription input_attributes[32];
    VkPipelineDepthStencilStateCreateInfo ds_desc = {0};
    unsigned int strides[MAX_INPUT_BINDINGS] = {0};
    VkPipelineShaderStageCreateInfo stage_desc[5];
    unsigned int stage_count = 0, viewport_count;
    VkDevice device = context->device;
    VkPipeline pipeline;
    unsigned int i;
    VkResult vr;
    int ret;

    init_compile_options(runner);
    init_parameters(runner);

    memset(stage_desc, 0, sizeof(stage_desc));
    /* Create the fragment stage before the vertex stage; for d3dbc shaders we
     * need the fragment shader input signature to build the varying map. */
    ret = create_shader_stage(runner, &stage_desc[stage_count++], SHADER_TYPE_PS, VK_SHADER_STAGE_FRAGMENT_BIT);
    ret &= create_shader_stage(runner, &stage_desc[stage_count++], SHADER_TYPE_VS, VK_SHADER_STAGE_VERTEX_BIT);

    if (runner->r.shader_source[SHADER_TYPE_HS])
    {
        ret &= create_shader_stage(runner, &stage_desc[stage_count++],
                SHADER_TYPE_HS, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT);
        ret &= create_shader_stage(runner, &stage_desc[stage_count++],
                SHADER_TYPE_DS, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT);
    }

    if (runner->r.shader_source[SHADER_TYPE_GS])
        ret &= create_shader_stage(runner, &stage_desc[stage_count++], SHADER_TYPE_GS, VK_SHADER_STAGE_GEOMETRY_BIT);

    if (!ret)
    {
        trace("Failed to compile SPIR-V shader(s).\n");
        for (i = 0; i < ARRAY_SIZE(stage_desc); ++i)
            VK_CALL(vkDestroyShaderModule(device, stage_desc[i].module, NULL));
        free_d3d_blobs(runner);
        return VK_NULL_HANDLE;
    }

    if (runner->r.input.element_count > ARRAY_SIZE(input_attributes))
        fatal_error("Input element count %zu is too high.\n", runner->r.input.element_count);

    for (i = 0; i < runner->r.input.element_count; ++i)
    {
        const struct input_element *element = &runner->r.input.elements[i];
        const struct vkd3d_shader_signature_element *signature_element;
        VkVertexInputAttributeDescription *attribute;
        unsigned int offset;

        if (element->slot >= ARRAY_SIZE(strides))
            fatal_error("Unsupported input slot %u.\n", element->slot);

        offset = strides[element->slot];
        strides[element->slot] += element->texel_size;

        if (!(signature_element = vkd3d_shader_find_signature_element(
                &runner->signatures[SHADER_TYPE_VS].input, element->name, element->index, 0)))
            continue;

        attribute = &input_attributes[input_desc.vertexAttributeDescriptionCount++];
        attribute->location = signature_element->register_index;
        attribute->binding = element->slot;
        attribute->format = get_format_info(element->format)->vk_format;
        attribute->offset = offset;
    }

    input_desc.pVertexAttributeDescriptions = input_attributes;
    input_desc.pVertexBindingDescriptions = input_bindings;

    blend_desc.attachmentCount = 0;
    blend_desc.pAttachments = attachment_desc;

    for (i = 0; i < runner->r.resource_count; ++i)
    {
        const struct vulkan_resource *resource = vulkan_resource(runner->r.resources[i]);

        switch (resource->r.desc.type)
        {
            case RESOURCE_TYPE_TEXTURE:
            case RESOURCE_TYPE_UAV:
            case RESOURCE_TYPE_UNIFORM_BUFFER:
                break;

            case RESOURCE_TYPE_RENDER_TARGET:
                attachment_desc[blend_desc.attachmentCount++].colorWriteMask =
                        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                        | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
                break;

            case RESOURCE_TYPE_DEPTH_STENCIL:
                ds_desc.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
                ds_desc.pNext = NULL;
                ds_desc.flags = 0;
                ds_desc.depthTestEnable = VK_TRUE;
                ds_desc.depthWriteEnable = VK_TRUE;
                ds_desc.depthCompareOp = vk_compare_op_from_d3d12(runner->r.depth_func);
                ds_desc.depthBoundsTestEnable = runner->r.depth_bounds;
                if (runner->r.stencil_enable)
                {
                    ds_desc.stencilTestEnable = VK_TRUE;
                    ds_desc.front.failOp = vk_stencil_op_from_d3d12(runner->r.stencil.StencilFailOp);
                    ds_desc.front.passOp = vk_stencil_op_from_d3d12(runner->r.stencil.StencilPassOp);
                    ds_desc.front.depthFailOp = vk_stencil_op_from_d3d12(runner->r.stencil.StencilDepthFailOp);
                    ds_desc.front.compareOp = vk_compare_op_from_d3d12(runner->r.stencil.StencilFunc);
                    ds_desc.front.compareMask = 0xff;
                    ds_desc.front.writeMask = 0xff;
                    ds_desc.front.reference = runner->r.stencil_ref;
                    ds_desc.back = ds_desc.front;
                }
                ds_desc.minDepthBounds = runner->r.depth_min;
                ds_desc.maxDepthBounds = runner->r.depth_max;
                pipeline_desc.pDepthStencilState = &ds_desc;
                break;

            case RESOURCE_TYPE_VERTEX_BUFFER:
            {
                VkVertexInputBindingDescription *binding = &input_bindings[input_desc.vertexBindingDescriptionCount++];

                binding->binding = resource->r.desc.slot;
                binding->stride = strides[binding->binding];
                binding->inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
                break;
            }
        }
    }

    ia_desc.topology = vulkan_primitive_topology_from_d3d(primitive_topology);

    viewport_count = max(runner->r.viewport_count, 1);
    for (i = 0; i < runner->r.viewport_count; ++i)
    {
        viewports[i].x = runner->r.viewports[i].x;
        viewports[i].y = runner->r.viewports[i].y + runner->r.viewports[i].height;
        viewports[i].width = runner->r.viewports[i].width;
        viewports[i].height = -runner->r.viewports[i].height;
        viewports[i].maxDepth = 1.0f;
        scissor_rects[i].offset.x = 0;
        scissor_rects[i].offset.y = 0;
        scissor_rects[i].extent = runner->rt_size;
    }
    if (runner->r.shader_model < SHADER_MODEL_4_0)
    {
        for (i = 0; i < viewport_count; ++i)
        {
            viewports[i].x += 0.5f;
            viewports[i].y += 0.5f;
        }
    }

    vp_desc.viewportCount = viewport_count;
    vp_desc.pViewports = viewports;
    vp_desc.scissorCount = viewport_count;
    vp_desc.pScissors = scissor_rects;

    rs_desc.cullMode = VK_CULL_MODE_NONE;
    rs_desc.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs_desc.lineWidth = 1.0f;

    ms_desc.rasterizationSamples = runner->r.sample_count;
    ms_desc.pSampleMask = &runner->r.sample_mask;

    pipeline_desc.stageCount = stage_count;
    pipeline_desc.pStages = stage_desc;
    pipeline_desc.pVertexInputState = &input_desc;
    pipeline_desc.pInputAssemblyState = &ia_desc;
    pipeline_desc.pViewportState = &vp_desc;
    pipeline_desc.pRasterizationState = &rs_desc;
    pipeline_desc.pMultisampleState = &ms_desc;
    pipeline_desc.pColorBlendState = &blend_desc;
    pipeline_desc.layout = pipeline_layout;
    pipeline_desc.renderPass = render_pass;
    pipeline_desc.subpass = 0;

    if (runner->r.shader_source[SHADER_TYPE_HS])
    {
        tessellation_info.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
        tessellation_info.pNext = NULL;
        tessellation_info.flags = 0;
        tessellation_info.patchControlPoints
                = max(primitive_topology - D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1, 1);
        pipeline_desc.pTessellationState = &tessellation_info;
    }

    vr = VK_CALL(vkCreateGraphicsPipelines(context->device, VK_NULL_HANDLE, 1, &pipeline_desc, NULL, &pipeline));
    todo_if(runner->r.is_todo) bug_if(runner->r.is_bug)
    ok(vr == VK_SUCCESS, "Failed to create graphics pipeline, vr %d.\n", vr);

    for (i = 0; i < ARRAY_SIZE(stage_desc); ++i)
        VK_CALL(vkDestroyShaderModule(device, stage_desc[i].module, NULL));
    free_d3d_blobs(runner);

    return pipeline;
}

static VkPipeline create_compute_pipeline(struct vulkan_shader_runner *runner, VkPipelineLayout pipeline_layout)
{
    VkComputePipelineCreateInfo pipeline_desc = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    const struct vulkan_test_context *context = &runner->context;
    VkPipeline pipeline;
    VkResult vr;
    bool ret;

    init_compile_options(runner);
    init_parameters(runner);

    ret = create_shader_stage(runner, &pipeline_desc.stage, SHADER_TYPE_CS, VK_SHADER_STAGE_COMPUTE_BIT);
    if (!ret)
    {
        trace("Failed to compile SPIR-V shader.\n");
        free_d3d_blobs(runner);
        return VK_NULL_HANDLE;
    }

    pipeline_desc.layout = pipeline_layout;

    vr = VK_CALL(vkCreateComputePipelines(context->device, VK_NULL_HANDLE, 1, &pipeline_desc, NULL, &pipeline));
    todo_if(runner->r.is_todo) bug_if(runner->r.is_bug)
    ok(vr == VK_SUCCESS, "Failed to create compute pipeline, vr %d.\n", vr);

    VK_CALL(vkDestroyShaderModule(context->device, pipeline_desc.stage.module, NULL));
    free_d3d_blobs(runner);

    return pipeline;
}

static VkSamplerAddressMode vk_address_mode_from_d3d12(D3D12_TEXTURE_ADDRESS_MODE mode)
{
    switch (mode)
    {
        case D3D12_TEXTURE_ADDRESS_MODE_WRAP:
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case D3D12_TEXTURE_ADDRESS_MODE_MIRROR:
            return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case D3D12_TEXTURE_ADDRESS_MODE_CLAMP:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case D3D12_TEXTURE_ADDRESS_MODE_BORDER:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default:
            fatal_error("Unhandled sampler address mode %#x.\n", mode);
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static VkSamplerReductionModeEXT vk_reduction_mode_from_d3d12(D3D12_FILTER filter)
{
    D3D12_FILTER_REDUCTION_TYPE r = D3D12_DECODE_FILTER_REDUCTION(filter);

    switch (r)
    {
        case D3D12_FILTER_REDUCTION_TYPE_STANDARD:
        case D3D12_FILTER_REDUCTION_TYPE_COMPARISON:
            return VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
        case D3D12_FILTER_REDUCTION_TYPE_MINIMUM:
            return VK_SAMPLER_REDUCTION_MODE_MIN;
        case D3D12_FILTER_REDUCTION_TYPE_MAXIMUM:
            return VK_SAMPLER_REDUCTION_MODE_MAX;
        default:
            fatal_error("Unhandled reduction type %#x.\n", r);
    }
}

static VkDescriptorSetLayout create_descriptor_set_layout(struct vulkan_shader_runner *runner)
{
    VkDescriptorSetLayoutCreateInfo set_desc = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    VkDescriptorSetLayoutBinding bindings[MAX_RESOURCES + MAX_SAMPLERS];
    const struct vulkan_test_context *context = &runner->context;
    VkDescriptorSetLayoutBinding *binding;
    VkDescriptorSetLayout set_layout;
    uint32_t binding_index = 0;
    size_t i;

    if (runner->r.resource_count > ARRAY_SIZE(bindings))
        fatal_error("Resource count %zu is too high.\n", runner->r.resource_count);

    set_desc.pBindings = bindings;

    for (i = 0; i < runner->r.descriptor_count; ++i)
    {
        const struct descriptor_mapping *mapping = &runner->r.descriptors[i];

        binding = &bindings[set_desc.bindingCount++];
        binding->binding = binding_index++;
        binding->descriptorCount = mapping->count;
        binding->stageFlags = VK_SHADER_STAGE_ALL;
        binding->pImmutableSamplers = NULL;

        switch (mapping->type)
        {
            case VKD3D_SHADER_DESCRIPTOR_TYPE_SRV:
                binding->descriptorType = is_mapping_buffer(runner, mapping) ?
                        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                break;

            case VKD3D_SHADER_DESCRIPTOR_TYPE_UAV:
                binding->descriptorType = is_mapping_buffer(runner, mapping) ?
                        VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                break;

            default:
                fatal_error("Unexpected descriptor type %#x.\n", mapping->type);
        }
    }

    for (i = 0; i < runner->r.sampler_count; ++i)
    {
        VkSamplerCreateInfo sampler_desc = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        struct vulkan_sampler *vulkan_sampler = &runner->samplers[i];
        const struct sampler *sampler = &runner->r.samplers[i];
        VkSamplerReductionModeCreateInfoEXT reduction_desc;

        reduction_desc.reductionMode = vk_reduction_mode_from_d3d12(sampler->filter);
        if (reduction_desc.reductionMode != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE)
        {
            sampler_desc.pNext = &reduction_desc;
            reduction_desc.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO_EXT;
            reduction_desc.pNext = NULL;
        }

        sampler_desc.magFilter = (sampler->filter & 0x4) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sampler_desc.minFilter = (sampler->filter & 0x10) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sampler_desc.mipmapMode = (sampler->filter & 0x1) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sampler_desc.addressModeU = vk_address_mode_from_d3d12(sampler->u_address);
        sampler_desc.addressModeV = vk_address_mode_from_d3d12(sampler->v_address);
        sampler_desc.addressModeW = vk_address_mode_from_d3d12(sampler->w_address);
        sampler_desc.compareEnable = !!sampler->func;
        sampler_desc.compareOp = sampler->func ? vk_compare_op_from_d3d12(sampler->func) : 0;
        sampler_desc.maxLod = FLT_MAX;

        VK_CALL(vkCreateSampler(context->device, &sampler_desc, NULL, &vulkan_sampler->vk_sampler));
        vulkan_sampler->binding = binding_index++;

        binding = &bindings[set_desc.bindingCount++];

        binding->binding = vulkan_sampler->binding;
        binding->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        binding->descriptorCount = 1;
        binding->stageFlags = VK_SHADER_STAGE_ALL;
        binding->pImmutableSamplers = &vulkan_sampler->vk_sampler;
    }

    VK_CALL(vkCreateDescriptorSetLayout(context->device, &set_desc, NULL, &set_layout));

    return set_layout;
}

static void bind_resources(struct vulkan_shader_runner *runner, VkPipelineBindPoint bind_point,
        VkDescriptorSetLayout set_layout, VkPipelineLayout pipeline_layout)
{
    VkDescriptorSetAllocateInfo set_desc = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    const struct vulkan_test_context *context = &runner->context;
    VkCommandBuffer cmd_buffer = context->cmd_buffer;
    VkDescriptorSet descriptor_set;
    uint32_t offset, size;
    unsigned int i, j;

    set_desc.descriptorPool = context->descriptor_pool;
    set_desc.descriptorSetCount = 1;
    set_desc.pSetLayouts = &set_layout;

    VK_CALL(vkAllocateDescriptorSets(context->device, &set_desc, &descriptor_set));

    for (i = 0; i < runner->r.descriptor_count; ++i)
    {
        const struct descriptor_mapping *mapping = &runner->r.descriptors[i];

        for (j = 0; j < mapping->count; ++j)
        {
            VkWriteDescriptorSet write = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            const struct vulkan_resource *resource = find_resource(runner, mapping, j);
            VkDescriptorImageInfo image_info = { 0 };

            write.dstSet = descriptor_set;
            write.dstBinding = i;
            write.dstArrayElement = j;
            write.descriptorCount = 1;

            switch (mapping->type)
            {
                case VKD3D_SHADER_DESCRIPTOR_TYPE_SRV:
                    if (is_mapping_buffer(runner, mapping))
                    {
                        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
                        write.pTexelBufferView = &resource->buffer_view;
                    }
                    else
                    {
                        image_info.imageView = resource->image_view;
                        image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                        write.pImageInfo = &image_info;
                    }
                    break;

                case VKD3D_SHADER_DESCRIPTOR_TYPE_UAV:
                    if (is_mapping_buffer(runner, mapping))
                    {
                        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
                        write.pTexelBufferView = &resource->buffer_view;
                    }
                    else
                    {
                        image_info.imageView = resource->image_view;
                        image_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                        write.pImageInfo = &image_info;
                    }
                    break;

                default:
                    fatal_error("Invalid descriptor type %#x.\n", mapping->type);
            }

            VK_CALL(vkUpdateDescriptorSets(context->device, 1, &write, 0, NULL));
        }
    }

    for (i = 0; i < runner->r.resource_count; ++i)
    {
        const struct vulkan_resource *resource = vulkan_resource(runner->r.resources[i]);
        static const VkDeviceSize zero_offset;

        switch (resource->r.desc.type)
        {
            case RESOURCE_TYPE_VERTEX_BUFFER:
                if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
                    VK_CALL(vkCmdBindVertexBuffers(cmd_buffer, resource->r.desc.slot,
                            1, &resource->buffer, &zero_offset));
                break;

            case RESOURCE_TYPE_TEXTURE:
            case RESOURCE_TYPE_UAV:
            case RESOURCE_TYPE_RENDER_TARGET:
            case RESOURCE_TYPE_DEPTH_STENCIL:
            case RESOURCE_TYPE_UNIFORM_BUFFER:
                break;
        }
    }

    VK_CALL(vkCmdBindDescriptorSets(cmd_buffer, bind_point, pipeline_layout, 0, 1, &descriptor_set, 0, NULL));

    for (i = 0, offset = 0; i < ARRAY_SIZE(runner->r.uniform_buffers); ++i)
    {
        const struct uniform_buffer *u = &runner->r.uniform_buffers[i];

        if (!u->count)
            continue;

        size = u->count * sizeof(*u->elements);
        VK_CALL(vkCmdPushConstants(cmd_buffer, pipeline_layout, VK_SHADER_STAGE_ALL, offset, size, u->elements));
        offset += size;
    }

    /* The descriptor set will be freed by resetting the descriptor pool. */
}

static void create_render_pass_and_framebuffer(struct vulkan_shader_runner *runner,
        VkRenderPass *render_pass, VkFramebuffer *fb)
{
    VkRenderPassCreateInfo render_pass_desc = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    VkFramebufferCreateInfo fb_desc = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    VkAttachmentReference ds_ref = {0}, color_refs[MAX_RESOURCES] = {0};
    VkAttachmentDescription attachment_descs[MAX_RESOURCES] = {0};
    const struct vulkan_test_context *context = &runner->context;
    unsigned int i, color_ref_count = 0, view_count = 0;
    VkSubpassDescription subpass_desc = {0};
    VkImageView views[MAX_RESOURCES];
    unsigned int layer_count = ~0u;
    VkImageLayout layout;
    bool is_ds;

    runner->rt_size.width = ~0u;
    runner->rt_size.height = ~0u;
    for (i = 0; i < runner->r.resource_count; ++i)
    {
        const struct vulkan_resource *resource = vulkan_resource(runner->r.resources[i]);
        VkAttachmentDescription *attachment_desc = &attachment_descs[view_count];
        VkAttachmentReference *color_ref = &color_refs[color_ref_count];

        if (resource->r.desc.type != RESOURCE_TYPE_RENDER_TARGET && resource->r.desc.type != RESOURCE_TYPE_DEPTH_STENCIL)
            continue;

        is_ds = resource->r.desc.type == RESOURCE_TYPE_DEPTH_STENCIL;
        layout = is_ds ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        attachment_desc->format = resource->format->vk_format;
        attachment_desc->samples = max(resource->r.desc.sample_count, 1);
        attachment_desc->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment_desc->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment_desc->stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment_desc->stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachment_desc->initialLayout = layout;
        attachment_desc->finalLayout = layout;

        if (is_ds)
        {
            ds_ref.attachment = view_count;
            ds_ref.layout = layout;
            subpass_desc.pDepthStencilAttachment = &ds_ref;
        }
        else
        {
            color_ref->attachment = view_count;
            color_ref->layout = layout;
            ++color_ref_count;
        }

        if (resource->r.desc.width < runner->rt_size.width)
            runner->rt_size.width = resource->r.desc.width;
        if (resource->r.desc.height < runner->rt_size.height)
            runner->rt_size.height = resource->r.desc.height;
        if (resource->r.desc.layer_count < layer_count)
            layer_count = resource->r.desc.layer_count;

        views[view_count++] = resource->image_view;
    }

    subpass_desc.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass_desc.colorAttachmentCount = color_ref_count;
    subpass_desc.pColorAttachments = color_refs;

    render_pass_desc.attachmentCount = view_count;
    render_pass_desc.pAttachments = attachment_descs;
    render_pass_desc.subpassCount = 1;
    render_pass_desc.pSubpasses = &subpass_desc;

    VK_CALL(vkCreateRenderPass(context->device, &render_pass_desc, NULL, render_pass));

    fb_desc.renderPass = *render_pass;
    fb_desc.attachmentCount = view_count;
    fb_desc.pAttachments = views;
    fb_desc.width = runner->rt_size.width;
    fb_desc.height = runner->rt_size.height;
    fb_desc.layers = layer_count;

    VK_CALL(vkCreateFramebuffer(context->device, &fb_desc, NULL, fb));
}

static bool vulkan_runner_dispatch(struct shader_runner *r, unsigned int x, unsigned int y, unsigned int z)
{
    struct vulkan_shader_runner *runner = vulkan_shader_runner(r);
    const struct vulkan_test_context *context = &runner->context;
    VkCommandBuffer cmd_buffer = context->cmd_buffer;
    VkDevice device = context->device;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipeline_layout;
    VkPipeline pipeline;
    bool ret = false;
    unsigned int i;

    /* Create this before compiling shaders, it will assign resource bindings. */
    set_layout = create_descriptor_set_layout(runner);

    pipeline_layout = create_pipeline_layout(runner, set_layout);
    if (!(pipeline = create_compute_pipeline(runner, pipeline_layout)))
        goto out;

    begin_command_buffer(context);

    VK_CALL(vkCmdBindPipeline(cmd_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline));

    bind_resources(runner, VK_PIPELINE_BIND_POINT_COMPUTE, set_layout, pipeline_layout);

    VK_CALL(vkCmdDispatch(cmd_buffer, x, y, z));

    end_command_buffer(context);

    VK_CALL(vkDestroyPipeline(device, pipeline, NULL));
    VK_CALL(vkResetDescriptorPool(device, context->descriptor_pool, 0));

    ret = true;
out:
    for (i = 0; i < runner->r.sampler_count; ++i)
        VK_CALL(vkDestroySampler(device, runner->samplers[i].vk_sampler, NULL));

    VK_CALL(vkDestroyPipelineLayout(device, pipeline_layout, NULL));
    VK_CALL(vkDestroyDescriptorSetLayout(device, set_layout, NULL));

    return ret;
}

static bool vulkan_runner_dispatch_mesh(struct shader_runner *r, unsigned int x, unsigned int y, unsigned int z)
{
    fatal_error("Mesh shaders are not supported.\n");
}

static void vulkan_runner_clear(struct shader_runner *r, struct resource *res,
        const struct vec4 *clear_value, uint32_t stencil)
{
    struct vulkan_shader_runner *runner = vulkan_shader_runner(r);
    struct vulkan_resource *resource = vulkan_resource(res);

    size_t width = resource->r.desc.width, height = resource->r.desc.height;
    const struct vulkan_test_context *context = &runner->context;
    VkSubpassDescription sub_pass_desc = {0};
    VkAttachmentDescription attachment_desc;
    VkRenderPassCreateInfo pass_desc = {0};
    VkAttachmentReference attachment_ref;
    VkDevice device = context->device;
    VkRenderPassBeginInfo begin_desc;
    VkFramebufferCreateInfo fb_desc;
    VkClearValue vk_clear_value;
    VkRenderPass render_pass;
    VkFramebuffer fb;

    attachment_desc.flags = 0;
    attachment_desc.format = resource->format->vk_format;
    attachment_desc.samples = max(resource->r.desc.sample_count, 1);
    attachment_desc.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment_desc.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (resource->format->vk_aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT)
    {
        attachment_desc.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment_desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    else
    {
        attachment_desc.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment_desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }

    sub_pass_desc.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;

    switch (resource->r.desc.type)
    {
        case RESOURCE_TYPE_RENDER_TARGET:
            attachment_desc.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            sub_pass_desc.colorAttachmentCount = 1;
            sub_pass_desc.pColorAttachments = &attachment_ref;
            memcpy(vk_clear_value.color.float32, clear_value, sizeof(vk_clear_value.color.float32));
            break;

        case RESOURCE_TYPE_DEPTH_STENCIL:
            attachment_desc.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            sub_pass_desc.pDepthStencilAttachment = &attachment_ref;
            vk_clear_value.depthStencil.depth = clear_value->x;
            vk_clear_value.depthStencil.stencil = stencil;
            break;

        default:
            fatal_error("Clears are not implemented for resource type %u.\n", resource->r.desc.type);
    }

    attachment_desc.finalLayout = attachment_desc.initialLayout;

    attachment_ref.attachment = 0;
    attachment_ref.layout = attachment_desc.initialLayout;

    begin_command_buffer(context);

    pass_desc.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    pass_desc.attachmentCount = 1;
    pass_desc.pAttachments = &attachment_desc;
    pass_desc.subpassCount = 1;
    pass_desc.pSubpasses = &sub_pass_desc;
    VK_CALL(vkCreateRenderPass(device, &pass_desc, NULL, &render_pass));

    fb_desc.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb_desc.pNext = NULL;
    fb_desc.flags = 0;
    fb_desc.renderPass = render_pass;
    fb_desc.attachmentCount = 1;
    fb_desc.pAttachments = &resource->image_view;
    fb_desc.width = width;
    fb_desc.height = height;
    fb_desc.layers = resource->r.desc.layer_count;
    VK_CALL(vkCreateFramebuffer(device, &fb_desc, NULL, &fb));

    begin_desc.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin_desc.pNext = NULL;
    begin_desc.renderPass = render_pass;
    begin_desc.framebuffer = fb;
    begin_desc.clearValueCount = 1;
    begin_desc.pClearValues = &vk_clear_value;
    begin_desc.renderArea.offset.x = 0;
    begin_desc.renderArea.offset.y = 0;
    begin_desc.renderArea.extent.width = width;
    begin_desc.renderArea.extent.height = height;
    VK_CALL(vkCmdBeginRenderPass(context->cmd_buffer, &begin_desc, VK_SUBPASS_CONTENTS_INLINE));
    VK_CALL(vkCmdEndRenderPass(context->cmd_buffer));

    end_command_buffer(context);

    VK_CALL(vkDestroyRenderPass(device, render_pass, NULL));
    VK_CALL(vkDestroyFramebuffer(device, fb, NULL));
}

static bool vulkan_runner_draw(struct shader_runner *r, D3D_PRIMITIVE_TOPOLOGY primitive_topology,
        unsigned int vertex_count, unsigned int instance_count, unsigned int first_vertex, unsigned int first_instance)
{
    VkRenderPassBeginInfo pass_begin_desc = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    struct vulkan_shader_runner *runner = vulkan_shader_runner(r);
    const struct vulkan_test_context *context = &runner->context;
    VkCommandBuffer cmd_buffer = context->cmd_buffer;
    VkDevice device = context->device;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipeline_layout;
    VkRenderPass render_pass;
    VkPipeline pipeline;
    VkFramebuffer fb;
    bool ret = false;
    unsigned int i;

    create_render_pass_and_framebuffer(runner, &render_pass, &fb);

    /* Create this before compiling shaders, it will assign resource bindings. */
    set_layout = create_descriptor_set_layout(runner);

    pipeline_layout = create_pipeline_layout(runner, set_layout);
    if (!(pipeline = create_graphics_pipeline(runner, render_pass, pipeline_layout, primitive_topology)))
        goto out;

    begin_command_buffer(context);

    pass_begin_desc.renderPass = render_pass;
    pass_begin_desc.framebuffer = fb;
    pass_begin_desc.renderArea.extent = runner->rt_size;

    VK_CALL(vkCmdBeginRenderPass(cmd_buffer, &pass_begin_desc, VK_SUBPASS_CONTENTS_INLINE));

    VK_CALL(vkCmdBindPipeline(cmd_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline));

    bind_resources(runner, VK_PIPELINE_BIND_POINT_GRAPHICS, set_layout, pipeline_layout);

    VK_CALL(vkCmdDraw(cmd_buffer, vertex_count, instance_count, first_vertex, first_instance));

    VK_CALL(vkCmdEndRenderPass(cmd_buffer));
    end_command_buffer(context);

    VK_CALL(vkDestroyPipeline(device, pipeline, NULL));
    VK_CALL(vkResetDescriptorPool(device, context->descriptor_pool, 0));

    ret = true;
out:
    for (i = 0; i < runner->r.sampler_count; ++i)
        VK_CALL(vkDestroySampler(device, runner->samplers[i].vk_sampler, NULL));

    VK_CALL(vkDestroyPipelineLayout(device, pipeline_layout, NULL));
    VK_CALL(vkDestroyDescriptorSetLayout(device, set_layout, NULL));
    VK_CALL(vkDestroyRenderPass(device, render_pass, NULL));
    VK_CALL(vkDestroyFramebuffer(device, fb, NULL));

    return ret;
}

static VkImageLayout resource_get_layout(struct resource *r)
{
    if (r->desc.type == RESOURCE_TYPE_RENDER_TARGET)
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    if (r->desc.type == RESOURCE_TYPE_DEPTH_STENCIL)
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    if (r->desc.type == RESOURCE_TYPE_TEXTURE)
        return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return VK_IMAGE_LAYOUT_GENERAL;
}

static bool vulkan_runner_copy(struct shader_runner *r, struct resource *src, struct resource *dst)
{
    struct vulkan_shader_runner *runner = vulkan_shader_runner(r);
    const struct vulkan_test_context *context = &runner->context;
    VkImageAspectFlags aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT;
    struct vulkan_resource *s = vulkan_resource(src);
    struct vulkan_resource *d = vulkan_resource(dst);
    VkImageLayout src_layout, dst_layout;
    VkImageCopy vk_image_copy;
    unsigned int l;

    if (src->desc.dimension == RESOURCE_DIMENSION_BUFFER || src->desc.layer_count > 1)
        return false;

    if (src->desc.type == RESOURCE_TYPE_DEPTH_STENCIL)
        aspect_mask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;

    src_layout = resource_get_layout(src);
    dst_layout = resource_get_layout(dst);

    begin_command_buffer(context);
    transition_image_layout(context, s->image, aspect_mask, 0, 1, src_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition_image_layout(context, d->image, aspect_mask, 0, 1,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    vk_image_copy.srcSubresource = (VkImageSubresourceLayers){.aspectMask = aspect_mask, .layerCount = 1};
    vk_image_copy.srcOffset = (VkOffset3D){.x = 0, .y = 0, .z = 0};
    vk_image_copy.dstSubresource = vk_image_copy.srcSubresource;
    vk_image_copy.dstOffset = vk_image_copy.srcOffset;

    for (l = 0; l < src->desc.level_count; ++l)
    {
        vk_image_copy.srcSubresource.mipLevel = l;
        vk_image_copy.dstSubresource.mipLevel = l;
        vk_image_copy.extent.width = get_level_dimension(src->desc.width, l);
        vk_image_copy.extent.height = get_level_dimension(src->desc.height, l);
        vk_image_copy.extent.depth = get_level_dimension(src->desc.depth, l);

        VK_CALL(vkCmdCopyImage(context->cmd_buffer, s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                d->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &vk_image_copy));
    }

    transition_image_layout(context, d->image, aspect_mask, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_layout);
    transition_image_layout(context, s->image, aspect_mask, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src_layout);
    end_command_buffer(context);

    return true;
}

struct vulkan_resource_readback
{
    struct resource_readback rb;
    VkDeviceMemory memory;
    VkBuffer buffer;
};

static struct resource_readback *vulkan_runner_get_resource_readback(struct shader_runner *r,
        struct resource *res, unsigned int sub_resource_idx)
{
    struct vulkan_shader_runner *runner = vulkan_shader_runner(r);
    const struct vulkan_test_context *context = &runner->context;
    struct vulkan_resource_readback *rb = malloc(sizeof(*rb));
    struct vulkan_resource *resource = vulkan_resource(res);
    VkImageAspectFlags vk_aspect_mask;
    VkDevice device = context->device;
    VkBufferImageCopy region = {0};
    unsigned int layer, level;
    VkImageLayout layout;
    size_t slice_pitch;

    rb->rb.width = resource->r.desc.width;
    rb->rb.height = resource->r.desc.height;
    rb->rb.depth = resource->r.desc.depth;

    rb->rb.row_pitch = rb->rb.width * resource->r.desc.texel_size;
    slice_pitch = rb->rb.row_pitch * rb->rb.height;

    rb->buffer = create_vulkan_buffer(context, slice_pitch * rb->rb.depth,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &rb->memory);

    if (resource->r.desc.type == RESOURCE_TYPE_UAV && resource->r.desc.dimension == RESOURCE_DIMENSION_BUFFER)
    {
        void *data;

        VK_CALL(vkMapMemory(device, resource->memory, 0, VK_WHOLE_SIZE, 0, &data));
        VK_CALL(vkMapMemory(device, rb->memory, 0, VK_WHOLE_SIZE, 0, &rb->rb.data));
        memcpy(rb->rb.data, data, rb->rb.row_pitch * rb->rb.height);
        VK_CALL(vkUnmapMemory(device, resource->memory));
    }
    else
    {
        struct resource_desc resolved_desc = resource->r.desc;
        VkDeviceMemory resolved_memory = VK_NULL_HANDLE;
        VkImage resolved_image = VK_NULL_HANDLE;

        level = sub_resource_idx % resource->r.desc.level_count;
        layer = sub_resource_idx / resource->r.desc.level_count;
        vk_aspect_mask = resource->format->vk_aspect_mask;
        layout = resource_get_layout(res);

        begin_command_buffer(context);

        transition_image_layout(context, resource->image, vk_aspect_mask,
                layer, 1, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

        region.imageSubresource.aspectMask = vk_aspect_mask;
        region.imageSubresource.mipLevel = level;
        region.imageSubresource.baseArrayLayer = layer;
        region.imageSubresource.layerCount = 1;
        region.imageExtent.width = resource->r.desc.width;
        region.imageExtent.height = resource->r.desc.height;
        region.imageExtent.depth = resource->r.desc.depth;

        if (resource->r.desc.sample_count > 1)
        {
            VkImageResolve resolve_region = {{0}};

            resolve_region.srcSubresource.aspectMask = vk_aspect_mask;
            resolve_region.srcSubresource.layerCount = 1;
            resolve_region.dstSubresource.aspectMask = vk_aspect_mask;
            resolve_region.dstSubresource.layerCount = 1;
            resolve_region.extent.width = resource->r.desc.width;
            resolve_region.extent.height = resource->r.desc.height;
            resolve_region.extent.depth = 1;

            resolved_desc.sample_count = 1;
            resolved_image = create_vulkan_image(context, VK_IMAGE_TYPE_2D, resolved_desc.width,
                    resolved_desc.height, resolved_desc.depth, resolved_desc.level_count, resolved_desc.layer_count,
                    resolved_desc.sample_count, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    resource->format->vk_format, 0, &resolved_memory);
            transition_image_layout(context, resolved_image, vk_aspect_mask, layer, 1,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

            VK_CALL(vkCmdResolveImage(context->cmd_buffer, resource->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    resolved_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &resolve_region));
            transition_image_layout(context, resolved_image, vk_aspect_mask, layer, 1,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VK_CALL(vkCmdCopyImageToBuffer(context->cmd_buffer, resolved_image,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb->buffer, 1, &region));
        }
        else
        {
            VK_CALL(vkCmdCopyImageToBuffer(context->cmd_buffer, resource->image,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb->buffer, 1, &region));
        }

        transition_image_layout(context, resource->image, vk_aspect_mask,
                layer, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout);

        end_command_buffer(context);

        if (resource->r.desc.sample_count > 1)
        {
            VK_CALL(vkFreeMemory(device, resolved_memory, NULL));
            VK_CALL(vkDestroyImage(device, resolved_image, NULL));
        }

        VK_CALL(vkMapMemory(device, rb->memory, 0, VK_WHOLE_SIZE, 0, &rb->rb.data));
    }

    return &rb->rb;
}

static void vulkan_runner_release_readback(struct shader_runner *r, struct resource_readback *rb)
{
    struct vulkan_resource_readback *vulkan_rb = CONTAINING_RECORD(rb, struct vulkan_resource_readback, rb);
    struct vulkan_shader_runner *runner = vulkan_shader_runner(r);
    const struct vulkan_test_context *context = &runner->context;
    VkDevice device = context->device;

    VK_CALL(vkUnmapMemory(device, vulkan_rb->memory));

    VK_CALL(vkFreeMemory(device, vulkan_rb->memory, NULL));
    VK_CALL(vkDestroyBuffer(device, vulkan_rb->buffer, NULL));
    free(vulkan_rb);
}

static const struct shader_runner_ops vulkan_runner_ops =
{
    .create_resource = vulkan_runner_create_resource,
    .destroy_resource = vulkan_runner_destroy_resource,
    .dispatch = vulkan_runner_dispatch,
    .dispatch_mesh = vulkan_runner_dispatch_mesh,
    .clear = vulkan_runner_clear,
    .draw = vulkan_runner_draw,
    .copy = vulkan_runner_copy,
    .get_resource_readback = vulkan_runner_get_resource_readback,
    .release_readback = vulkan_runner_release_readback,
};

static bool is_option_separator(char c)
{
    return c == ',' || c == ';' || c == '\0';
}

static bool list_has_member(const char *string, const char *member)
{
    char prev_char, next_char;
    const char *p;

    p = string;
    while (p)
    {
        if ((p = strstr(p, member)))
        {
            prev_char = p > string ? p[-1] : 0;
            p += strlen(member);
            next_char = *p;

            if (is_option_separator(prev_char) && is_option_separator(next_char))
                return true;
        }
    }

    return false;
}

static bool check_device_extensions(struct vulkan_shader_runner *runner,
        struct vulkan_extension_list *enabled_extensions)
{
    const struct vulkan_test_context *context = &runner->context;
    VkPhysicalDevice phys_device = context->phys_device;
    VkExtensionProperties *extensions;
    const char *disabled_extensions;
    uint32_t i, count;

    static const struct
    {
        const char *name;
        bool required;
    }
    device_extensions[] =
    {
        {VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME},
        {VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME},
        {VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME},
        {VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME},
        {VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME},
        {VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME},
        {VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME},
        {VK_KHR_SHADER_DRAW_PARAMETERS_EXTENSION_NAME, true},
        {VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME},
        {VK_KHR_MAINTENANCE1_EXTENSION_NAME, true},
    };

    enabled_extensions->names = calloc(ARRAY_SIZE(device_extensions), sizeof(*enabled_extensions->names));
    enabled_extensions->count = 0;

    VK_CALL(vkEnumerateDeviceExtensionProperties(phys_device, NULL, &count, NULL));
    extensions = calloc(count, sizeof(*extensions));
    VK_CALL(vkEnumerateDeviceExtensionProperties(phys_device, NULL, &count, extensions));

    disabled_extensions = getenv("VKD3D_DISABLE_EXTENSIONS");

    for (i = 0; i < ARRAY_SIZE(device_extensions); ++i)
    {
        const char *name = device_extensions[i].name;

        if (list_has_member(disabled_extensions, name))
            continue;

        if (vk_extension_properties_contain(extensions, count, name))
        {
            enabled_extensions->names[enabled_extensions->count++] = name;
            if (!strcmp(name, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME))
                runner->caps.shader_caps[SHADER_CAP_ROV] = true;
            if (!strcmp(name, VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME))
                runner->caps.shader_caps[SHADER_CAP_MIN_LOD_CLAMP] = true;
            if (!strcmp(name, VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME))
                runner->caps.shader_caps[SHADER_CAP_FILTER_MINMAX] = true;
            if (!strcmp(name, VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME))
                runner->demote_to_helper_invocation = true;
            if (!strcmp(name, VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME))
                runner->caps.shader_caps[SHADER_CAP_STENCIL_EXPORT] = true;
            if (!strcmp(name, VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME))
                runner->caps.shader_caps[SHADER_CAP_RT_VP_ARRAY_INDEX] = true;
            if (!strcmp(name, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME))
                runner->driver_properties = true;
            if (!strcmp(name, VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME))
                runner->float_controls = true;
            continue;
        }

        if (device_extensions[i].required)
        {
            skip("The selected Vulkan device does not support %s.\n", name);
            free(enabled_extensions->names);
            free(extensions);
            return false;
        }
    }

    free(extensions);
    return true;
}

static void get_physical_device_info(struct vulkan_shader_runner *runner, struct physical_device_info *info)
{
    const struct vulkan_test_context *context = &runner->context;
    memset(info, 0, sizeof(*info));

    info->features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    if (runner->caps.shader_caps[SHADER_CAP_ROV])
    {
        info->features2.pNext = &info->interlock_features;
        info->interlock_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT;
    }

    if (runner->demote_to_helper_invocation)
    {
        void *list = info->features2.pNext;

        info->features2.pNext = &info->demote_to_helper_invocation_features;
        info->demote_to_helper_invocation_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES_EXT;
        info->demote_to_helper_invocation_features.pNext = list;
    }

    if (context->vkGetPhysicalDeviceFeatures2KHR)
        VK_CALL(vkGetPhysicalDeviceFeatures2KHR(context->phys_device, &info->features2));
    else
        VK_CALL(vkGetPhysicalDeviceFeatures(context->phys_device, &info->features2.features));

    info->properties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    if (runner->driver_properties)
    {
        void *list = info->properties2.pNext;

        info->properties2.pNext = &info->driver_properties;
        info->driver_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES_KHR;
        info->driver_properties.pNext = list;
    }

    if (runner->caps.shader_caps[SHADER_CAP_FILTER_MINMAX])
    {
        info->filter_minmax_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_FILTER_MINMAX_PROPERTIES_EXT;
        info->filter_minmax_properties.pNext = info->properties2.pNext;
        info->properties2.pNext = &info->filter_minmax_properties;
    }

    if (runner->float_controls)
    {
        info->float_controls_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES_KHR;
        info->float_controls_properties.pNext = info->properties2.pNext;
        info->properties2.pNext = &info->float_controls_properties;
    }

    if (context->vk_api_version >= VK_API_VERSION_1_1)
    {
        info->subgroup_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
        info->subgroup_properties.pNext = info->properties2.pNext;
        info->properties2.pNext = &info->subgroup_properties;
    }

    if (context->vkGetPhysicalDeviceFeatures2KHR)
        VK_CALL(vkGetPhysicalDeviceProperties2KHR(context->phys_device, &info->properties2));
    else
        VK_CALL(vkGetPhysicalDeviceProperties(context->phys_device, &info->properties2.properties));

    if (runner->caps.shader_caps[SHADER_CAP_FILTER_MINMAX]
            && (!info->filter_minmax_properties.filterMinmaxSingleComponentFormats
            || !info->filter_minmax_properties.filterMinmaxImageComponentMapping))
        runner->caps.shader_caps[SHADER_CAP_FILTER_MINMAX] = false;
}

static uint32_t get_format_support(const struct vulkan_test_context *context,
        const struct physical_device_info *device_info, enum DXGI_FORMAT format)
{
    VkFormatProperties properties;
    uint32_t ret = 0;

    VK_CALL(vkGetPhysicalDeviceFormatProperties(context->phys_device, get_format_info(format)->vk_format, &properties));
    if (((properties.linearTilingFeatures | properties.optimalTilingFeatures) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)
            && ((format == DXGI_FORMAT_R32_FLOAT || format == DXGI_FORMAT_R32_UINT || format == DXGI_FORMAT_R32_SINT)
            || device_info->features2.features.shaderStorageImageReadWithoutFormat))
        ret |= FORMAT_CAP_UAV_LOAD;

    return ret;
}

static bool init_vulkan_runner(struct vulkan_shader_runner *runner)
{
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT demote_to_helper_invocation_features;
    VkDeviceQueueCreateInfo queue_desc = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    VkDeviceCreateInfo device_desc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    const VkPhysicalDeviceFloatControlsPropertiesKHR *float_controls_properties;
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock_features;
    const VkPhysicalDeviceSubgroupProperties *subgroup_properties;
    struct vulkan_test_context *context = &runner->context;
    struct vulkan_extension_list enabled_extensions;
    const VkPhysicalDeviceFeatures *ret_features;
    static const float queue_priority = 1.0f;
    struct physical_device_info device_info;
    VkPhysicalDeviceFeatures features;
    VkFormatProperties format_props;
    uint32_t graphics_index;
    bool b;

    static const char *instance_extensions[] =
    {
        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
    };
    static const enum DXGI_FORMAT formats[] =
    {
        DXGI_FORMAT_R32_FLOAT,
        DXGI_FORMAT_R32_UINT,
        DXGI_FORMAT_R32_SINT,
        DXGI_FORMAT_R32G32B32A32_FLOAT,
        DXGI_FORMAT_R32G32B32A32_UINT,
        DXGI_FORMAT_R32G32B32A32_SINT,
        DXGI_FORMAT_R16G16B16A16_FLOAT,
        DXGI_FORMAT_R16G16B16A16_UINT,
        DXGI_FORMAT_R16G16B16A16_SINT,
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_FORMAT_R8G8B8A8_UINT,
        DXGI_FORMAT_R8G8B8A8_SINT,
        DXGI_FORMAT_R16_FLOAT,
        DXGI_FORMAT_R16_UINT,
        DXGI_FORMAT_R16_SINT,
        DXGI_FORMAT_R8_UNORM,
        DXGI_FORMAT_R8_UINT,
        DXGI_FORMAT_R8_SINT,
    };
    static const VkSubgroupFeatureFlags required_subgroup_features = VK_SUBGROUP_FEATURE_ARITHMETIC_BIT
            | VK_SUBGROUP_FEATURE_BASIC_BIT
            | VK_SUBGROUP_FEATURE_BALLOT_BIT
            | VK_SUBGROUP_FEATURE_SHUFFLE_BIT
            | VK_SUBGROUP_FEATURE_QUAD_BIT
            | VK_SUBGROUP_FEATURE_VOTE_BIT;
    static const VkSubgroupFeatureFlags required_stages = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

    if (!vulkan_test_context_init_instance(context, instance_extensions, ARRAY_SIZE(instance_extensions)))
        return false;

    if (!get_vulkan_queue_index(context, VK_QUEUE_GRAPHICS_BIT, &graphics_index))
    {
        skip("The selected Vulkan device does not support graphics operations.\n");
        goto out_destroy_context;
    }

    device_desc.pQueueCreateInfos = &queue_desc;
    device_desc.queueCreateInfoCount = 1;

    queue_desc.queueFamilyIndex = graphics_index;
    queue_desc.queueCount = 1;
    queue_desc.pQueuePriorities = &queue_priority;

    if (!check_device_extensions(runner, &enabled_extensions))
        goto out_destroy_context;
    device_desc.ppEnabledExtensionNames = enabled_extensions.names;
    device_desc.enabledExtensionCount = enabled_extensions.count;

    VK_CALL(vkGetPhysicalDeviceFormatProperties(context->phys_device, VK_FORMAT_R32G32B32A32_SFLOAT, &format_props));
    if (!(format_props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
    {
        skip("The selected Vulkan device does not support R32G32B32A32_SFLOAT render targets.\n");
        goto out_destroy_context;
    }

    runner->caps.runner = "Vulkan";
    runner->caps.compiler = HLSL_COMPILER;
    get_physical_device_info(runner, &device_info);
    ret_features = &device_info.features2.features;

    runner->caps.tags[SHADER_RUNNER_TAG_VULKAN].present = true;
    runner->caps.tags[SHADER_RUNNER_TAG_SPIRV].present = true;

    runner->caps.tags[SHADER_RUNNER_TAG_MVK].present = get_mvk_driver_version(&device_info.properties2.properties,
            &device_info.driver_properties, &runner->caps.tags[SHADER_RUNNER_TAG_MVK].major,
            &runner->caps.tags[SHADER_RUNNER_TAG_MVK].minor, &runner->caps.tags[SHADER_RUNNER_TAG_MVK].patch);

    runner->caps.tags[SHADER_RUNNER_TAG_METAL_PARAVIRTUAL].present =
            !strcmp(device_info.properties2.properties.deviceName, "Apple Paravirtual device");

    runner->caps.tags[SHADER_RUNNER_TAG_MESA].present = get_mesa_driver_version(&device_info.properties2.properties,
            &device_info.driver_properties, &runner->caps.tags[SHADER_RUNNER_TAG_MESA].major,
            &runner->caps.tags[SHADER_RUNNER_TAG_MESA].minor, &runner->caps.tags[SHADER_RUNNER_TAG_MESA].patch);

    runner->caps.tags[SHADER_RUNNER_TAG_LLVM].present = get_llvm_driver_version(
            &device_info.properties2.properties, &runner->caps.tags[SHADER_RUNNER_TAG_LLVM].major,
            &runner->caps.tags[SHADER_RUNNER_TAG_LLVM].minor, &runner->caps.tags[SHADER_RUNNER_TAG_LLVM].patch);

    if (device_info.driver_properties.driverID == VK_DRIVER_ID_MESA_LLVMPIPE)
        runner->caps.tags[SHADER_RUNNER_TAG_LLVMPIPE].present = true;

    if (device_info.driver_properties.driverID == VK_DRIVER_ID_MESA_RADV_KHR)
        runner->caps.tags[SHADER_RUNNER_TAG_RADV].present = true;

    if (device_info.driver_properties.driverID == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA)
        runner->caps.tags[SHADER_RUNNER_TAG_INTEL].present = true;

    runner->caps.shader_caps[SHADER_CAP_CLIP_PLANES] = true;
    runner->caps.shader_caps[SHADER_CAP_FOG] = true;
    runner->caps.shader_caps[SHADER_CAP_POINT_SIZE] = true;
    runner->caps.shader_caps[SHADER_CAP_TEXTURE_SWIZZLE] = true;
    float_controls_properties = &device_info.float_controls_properties;
    if (runner->float_controls
            && float_controls_properties->denormBehaviorIndependence != VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE_KHR
            && float_controls_properties->shaderDenormPreserveFloat32
            && float_controls_properties->shaderDenormPreserveFloat64
            && float_controls_properties->shaderDenormFlushToZeroFloat32)
        runner->denormal_control = true;
    if (runner->float_controls
            && float_controls_properties->shaderSignedZeroInfNanPreserveFloat16
            && float_controls_properties->shaderSignedZeroInfNanPreserveFloat32
            && float_controls_properties->shaderSignedZeroInfNanPreserveFloat64)
        runner->caps.shader_caps[SHADER_CAP_NO_REFACTORING] = true;

    subgroup_properties = &device_info.subgroup_properties;
    if (subgroup_properties->subgroupSize >= 4
            && (subgroup_properties->supportedOperations & required_subgroup_features) == required_subgroup_features
            && (subgroup_properties->supportedStages & required_stages) == required_stages)
        runner->caps.shader_caps[SHADER_CAP_WAVE_OPS] = true;

    device_desc.pEnabledFeatures = &features;
    memset(&features, 0, sizeof(features));

    /* FIXME: Probably make these optional. */

#define ENABLE_FEATURE(x) \
    do \
    { \
        if (!ret_features->x) \
        { \
            skip("The selected Vulkan device does not support " #x ".\n"); \
            goto out_destroy_context; \
        } \
        features.x = VK_TRUE; \
    } while (false)

    ENABLE_FEATURE(fragmentStoresAndAtomics);
    ENABLE_FEATURE(sampleRateShading);
    ENABLE_FEATURE(shaderClipDistance);
    ENABLE_FEATURE(shaderImageGatherExtended);
    ENABLE_FEATURE(shaderStorageImageWriteWithoutFormat);
    if (runner->caps.shader_caps[SHADER_CAP_RT_VP_ARRAY_INDEX])
        ENABLE_FEATURE(multiViewport);

    if (ret_features->tessellationShader)
    {
        features.tessellationShader = VK_TRUE;
        runner->caps.shader_caps[SHADER_CAP_TESSELLATION_SHADER] = true;
    }

    if (ret_features->geometryShader)
    {
        features.geometryShader = VK_TRUE;
        runner->caps.shader_caps[SHADER_CAP_GEOMETRY_SHADER] = true;
    }

    if (ret_features->shaderCullDistance)
    {
        features.shaderCullDistance = VK_TRUE;
        runner->caps.shader_caps[SHADER_CAP_CULL_DISTANCE] = true;
    }

    if (ret_features->shaderFloat64)
    {
        features.shaderFloat64 = VK_TRUE;
        runner->caps.shader_caps[SHADER_CAP_FLOAT64] = true;
    }

    if (ret_features->shaderInt64)
    {
        features.shaderInt64 = VK_TRUE;
        runner->caps.shader_caps[SHADER_CAP_INT64] = true;
    }

    if (ret_features->depthBounds)
    {
        features.depthBounds = VK_TRUE;
        runner->caps.shader_caps[SHADER_CAP_DEPTH_BOUNDS] = true;
    }

    if (device_info.interlock_features.fragmentShaderSampleInterlock
            && device_info.interlock_features.fragmentShaderPixelInterlock)
    {
        memset(&interlock_features, 0, sizeof(interlock_features));
        interlock_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT;
        interlock_features.pNext = (void *)device_desc.pNext;
        interlock_features.fragmentShaderSampleInterlock = VK_TRUE;
        interlock_features.fragmentShaderPixelInterlock = VK_TRUE;
        device_desc.pNext = &interlock_features;
    }
    else
    {
        runner->caps.shader_caps[SHADER_CAP_ROV] = false;
    }

    if (device_info.demote_to_helper_invocation_features.shaderDemoteToHelperInvocation)
    {
        memset(&demote_to_helper_invocation_features, 0, sizeof(demote_to_helper_invocation_features));
        demote_to_helper_invocation_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES_EXT;
        demote_to_helper_invocation_features.pNext = (void *)device_desc.pNext;
        demote_to_helper_invocation_features.shaderDemoteToHelperInvocation = VK_TRUE;
        device_desc.pNext = &demote_to_helper_invocation_features;
    }
    else
    {
        runner->demote_to_helper_invocation = false;
    }

    if (device_info.features2.features.shaderStorageImageReadWithoutFormat)
        runner->caps.format_caps[DXGI_FORMAT_UNKNOWN] |= FORMAT_CAP_UAV_LOAD;
    for (unsigned int i = 0; i < ARRAY_SIZE(formats); ++i)
    {
        runner->caps.format_caps[formats[i]] = get_format_support(context, &device_info, formats[i]);
    }

    b = vulkan_test_context_init_device(context, &device_desc, graphics_index, MAX_RESOURCES, MAX_SAMPLERS);
    free(enabled_extensions.names);

    if (b)
        return true;

out_destroy_context:
    vulkan_test_context_destroy(context);
    return false;
};

static void vulkan_shader_runner_cleanup(struct vulkan_shader_runner *runner)
{
    free(runner->parameters.elements);
    free(runner->compile_options.elements);
    vulkan_test_context_destroy(&runner->context);
}

static void run_tests(struct vulkan_shader_runner *runner, enum shading_language language,
        void *dxc_compiler, enum shader_model minimum_shader_model, enum shader_model maximum_shader_model)
{
    struct shader_runner_caps *caps = &runner->caps;

    runner->language = language;
    switch (language)
    {
        case D3DBC:
            caps->runner = "Vulkan/d3dbc";
            break;
        case DXIL:
            caps->runner = "Vulkan/dxil";
            break;
        case HLSL:
            caps->runner = "Vulkan/HLSL";
            break;
        case TPF:
            caps->runner = "Vulkan/tpf";
            break;
    }
    caps->compiler = language == DXIL ? "dxcompiler" : HLSL_COMPILER;
    caps->minimum_shader_model = minimum_shader_model;
    caps->maximum_shader_model = maximum_shader_model;
    /* Fog requires remapping, which is only correct for sm<4. */
    caps->shader_caps[SHADER_CAP_FOG] = maximum_shader_model < SHADER_MODEL_4_0;
    caps->tags[SHADER_RUNNER_TAG_D3DBC].present = language == D3DBC;
    caps->tags[SHADER_RUNNER_TAG_TPF].present = language == TPF;
    run_shader_tests(&runner->r, caps, &vulkan_runner_ops, dxc_compiler);
}

void run_shader_tests_vulkan(void *dxc_compiler)
{
    bool skip_d3dbc, skip_tpf, skip_dxil, skip_spirv_sm2, skip_spirv_sm4;
    struct vulkan_shader_runner runner = {0};

    skip_spirv_sm2 = test_skipping_execution("Vulkan/HLSL",  HLSL_COMPILER, SHADER_MODEL_2_0, SHADER_MODEL_3_0);
    skip_d3dbc     = test_skipping_execution("Vulkan/d3dbc", HLSL_COMPILER, SHADER_MODEL_2_0, SHADER_MODEL_3_0);
    skip_spirv_sm4 = test_skipping_execution("Vulkan/HLSL",  HLSL_COMPILER, SHADER_MODEL_4_0, SHADER_MODEL_5_1);
    skip_tpf       = test_skipping_execution("Vulkan/tpf",   HLSL_COMPILER, SHADER_MODEL_4_0, SHADER_MODEL_5_1);
    skip_dxil      = test_skipping_execution("Vulkan/dxil",  "dxcompiler",  SHADER_MODEL_6_0, SHADER_MODEL_MAX)
            || !dxc_compiler;

    if (skip_spirv_sm2 && skip_d3dbc && skip_spirv_sm4 && skip_tpf && skip_dxil)
        return;

    if (!init_vulkan_runner(&runner))
        return;

    if (!skip_spirv_sm2)
        run_tests(&runner, HLSL, NULL, SHADER_MODEL_2_0, SHADER_MODEL_3_0);
    if (!skip_d3dbc)
        run_tests(&runner, D3DBC, NULL, SHADER_MODEL_2_0, SHADER_MODEL_3_0);
    if (!skip_spirv_sm4)
        run_tests(&runner, HLSL, NULL, SHADER_MODEL_4_0, SHADER_MODEL_5_1);
    if (!skip_tpf)
        run_tests(&runner, TPF, NULL, SHADER_MODEL_4_0, SHADER_MODEL_5_1);
    if (!skip_dxil)
        run_tests(&runner, DXIL, dxc_compiler, SHADER_MODEL_6_0, SHADER_MODEL_MAX);

    vulkan_shader_runner_cleanup(&runner);
}

#endif
